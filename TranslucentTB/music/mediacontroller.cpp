#include "mediacontroller.hpp"

#include <Windows.h>
#include <audiopolicy.h>
#include <cwctype>
#include <mmdeviceapi.h>
#include <algorithm>
#include <wil/com.h>
#include <wil/resource.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Storage.Streams.h>

namespace wmc = winrt::Windows::Media::Control;
namespace wss = winrt::Windows::Storage::Streams;

namespace {
	int64_t DurationToMs(winrt::Windows::Foundation::TimeSpan ts) noexcept
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(ts).count();
	}

	std::wstring Trim(std::wstring_view sv)
	{
		size_t s = 0;
		while (s < sv.size() && std::iswspace(sv[s])) ++s;
		size_t e = sv.size();
		while (e > s && std::iswspace(sv[e - 1])) --e;
		return std::wstring(sv.substr(s, e - s));
	}

	std::wstring ToLower(std::wstring_view sv)
	{
		std::wstring out;
		out.reserve(sv.size());
		for (wchar_t c : sv)
		{
			out.push_back(static_cast<wchar_t>(std::towlower(c)));
		}
		return out;
	}
}

MediaController::MediaController(StateChangedCallback onStateChanged)
	: m_OnStateChanged(std::move(onStateChanged)),
	  m_Alive(std::make_shared<std::atomic<bool>>(true))
{
}

MediaController::~MediaController()
{
	Stop();
}

void MediaController::Start()
{
	m_Alive->store(true, std::memory_order_release);
	InitAsync(m_Alive);
}

void MediaController::Stop()
{
	m_Alive->store(false, std::memory_order_release);
	m_LyricsProvider.CancelPending();

	// Move revokers out of the mutex before revoking to avoid lock-order inversion with WinRT callbacks.
	SessionManager::SessionsChanged_revoker sessionsRevoker;
	SessionManager::CurrentSessionChanged_revoker currentRevoker;
	Session::MediaPropertiesChanged_revoker mediaRevoker;
	Session::PlaybackInfoChanged_revoker playbackRevoker;
	Session::TimelinePropertiesChanged_revoker timelineRevoker;

	{
		std::scoped_lock lock(m_Mutex);
		sessionsRevoker = std::move(m_SessionsChangedRevoker);
		currentRevoker = std::move(m_CurrentSessionChangedRevoker);
		mediaRevoker = std::move(m_MediaPropsRevoker);
		playbackRevoker = std::move(m_PlaybackInfoRevoker);
		timelineRevoker = std::move(m_TimelineRevoker);
		m_Session = nullptr;
		m_Manager = nullptr;
	}
}

winrt::fire_and_forget MediaController::InitAsync(std::shared_ptr<std::atomic<bool>> alive)
{
	try
	{
		auto manager = co_await SessionManager::RequestAsync();
		if (!alive->load(std::memory_order_acquire) || !manager)
		{
			co_return;
		}

		{
			std::scoped_lock lock(m_Mutex);
			if (!alive->load(std::memory_order_acquire))
			{
				co_return;
			}
			m_Manager = manager;
			m_SessionsChangedRevoker = m_Manager.SessionsChanged(winrt::auto_revoke, [this, alive](auto &&, auto &&)
			{
				if (alive->load(std::memory_order_acquire))
				{
					RefreshActiveSession();
				}
			});
			m_CurrentSessionChangedRevoker = m_Manager.CurrentSessionChanged(winrt::auto_revoke, [this, alive](auto &&, auto &&)
			{
				if (alive->load(std::memory_order_acquire))
				{
					RefreshActiveSession();
				}
			});
		}

		RefreshActiveSession();
	}
	catch (...)
	{
	}
}

void MediaController::RefreshActiveSession()
{
	Session chosen { nullptr };
	bool sessionChanged = false;

	{
		std::scoped_lock lock(m_Mutex);
		if (!m_Manager)
		{
			return;
		}

		try
		{
			const auto sessions = m_Manager.GetSessions();
			Session playingSession { nullptr };
			Session fallbackSession { nullptr };

			for (uint32_t i = 0; i < sessions.Size(); ++i)
			{
				auto s = sessions.GetAt(i);
				if (!s)
				{
					continue;
				}
				const auto info = s.GetPlaybackInfo();
				const auto status = info ? info.PlaybackStatus() : wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Closed;
				if (status == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing)
				{
					playingSession = s;
					break;
				}
				if (!fallbackSession && status != wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Closed)
				{
					fallbackSession = s;
				}
			}

			if (playingSession)
			{
				chosen = playingSession;
			}
			else
			{
				auto current = m_Manager.GetCurrentSession();
				if (current)
				{
					const auto info = current.GetPlaybackInfo();
					const auto status = info ? info.PlaybackStatus() : wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Closed;
					if (status != wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Closed)
					{
						chosen = current;
					}
				}
				if (!chosen)
				{
					chosen = fallbackSession;
				}
			}
		}
		catch (...)
		{
			chosen = nullptr;
		}

		if (chosen != m_Session)
		{
			DetachSession();
			sessionChanged = true;
			if (chosen)
			{
				m_UsingFallbackPlayer = false;
				AttachSession(chosen);
			}
			else if (!m_UsingFallbackPlayer)
			{
				m_State.HasSession = false;
				m_State.IsPlaying = false;
				m_State.Title.clear();
				m_State.Artist.clear();
				m_State.Album.clear();
				m_State.CoverBytes.clear();
				m_State.Lyrics = {};
				m_State.DurationMs = 0;
				m_State.PositionMs = 0;
				m_BasePositionMs = 0;
				m_HasSmtcTimeline = false;
				m_State.TrackVersion++;
				m_State.CoverVersion++;
				m_State.LyricsVersion++;
				m_LyricsProvider.CancelPending();
			}
		}
	}

	if (chosen)
	{
		UpdatePlaybackInfo(chosen);
		UpdateTimeline(chosen);
		if (sessionChanged)
		{
			const uint64_t reqId = m_MediaPropRequestId.fetch_add(1, std::memory_order_acq_rel) + 1;
			RefreshMediaPropertiesAsync(chosen, reqId, m_Alive);
		}
	}
	else if (sessionChanged)
	{
		NotifyChanged();
	}
}

void MediaController::AttachSession(const Session &session)
{
	m_Session = session;
	m_State.HasSession = true;

	auto alive = m_Alive;
	m_MediaPropsRevoker = m_Session.MediaPropertiesChanged(winrt::auto_revoke, [this, alive](const Session &sender, auto &&)
	{
		if (alive->load(std::memory_order_acquire))
		{
			const uint64_t reqId = m_MediaPropRequestId.fetch_add(1, std::memory_order_acq_rel) + 1;
			RefreshMediaPropertiesAsync(sender, reqId, alive);
		}
	});
	m_PlaybackInfoRevoker = m_Session.PlaybackInfoChanged(winrt::auto_revoke, [this, alive](const Session &sender, auto &&)
	{
		if (alive->load(std::memory_order_acquire))
		{
			UpdatePlaybackInfo(sender);
			RefreshActiveSession();
		}
	});
	m_TimelineRevoker = m_Session.TimelinePropertiesChanged(winrt::auto_revoke, [this, alive](const Session &sender, auto &&)
	{
		if (alive->load(std::memory_order_acquire))
		{
			UpdateTimeline(sender);
		}
	});
}

void MediaController::DetachSession()
{
	m_MediaPropsRevoker.revoke();
	m_PlaybackInfoRevoker.revoke();
	m_TimelineRevoker.revoke();
	m_Session = nullptr;
}

void MediaController::UpdatePlaybackInfo(const Session &session)
{
	try
	{
		const auto info = session.GetPlaybackInfo();
		if (!info)
		{
			return;
		}

		const auto status = info.PlaybackStatus();
		const bool isPlaying = (status == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing);
		const bool isStopped = (status == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Stopped ||
								status == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Closed);
		const auto controls = info.Controls();
		const auto now = std::chrono::steady_clock::now();
		bool reclaimedFromFallback = false;

		{
			std::scoped_lock lock(m_Mutex);
			if (m_Session != session)
			{
				return;
			}

			// If fallback player (e.g. NetEase Cloud Music) is active and SMTC is not playing, don't overwrite fallback state
			if (m_UsingFallbackPlayer && !isPlaying)
			{
				return;
			}

			if (m_UsingFallbackPlayer && isPlaying)
			{
				m_UsingFallbackPlayer = false;
				reclaimedFromFallback = true;
			}

			if (m_State.IsPlaying && !isPlaying)
			{
				const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_BaseTimestamp).count();
				m_BasePositionMs = std::max<int64_t>(0, m_BasePositionMs + elapsed);
				if (m_State.DurationMs > 0)
				{
					m_BasePositionMs = std::min(m_BasePositionMs, m_State.DurationMs);
				}
				m_BaseTimestamp = now;
				m_State.LastPausedTime = now;
			}
			else if (!m_State.IsPlaying && isPlaying)
			{
				m_BaseTimestamp = now;
			}

			m_State.HasSession = !isStopped;
			m_State.IsPlaying = isPlaying;
			if (controls)
			{
				m_State.CanPrevious = controls.IsPreviousEnabled();
				m_State.CanNext = controls.IsNextEnabled();
				m_State.CanPlayPause = controls.IsPlayPauseToggleEnabled() || controls.IsPlayEnabled() || controls.IsPauseEnabled();
			}
		}

		if (reclaimedFromFallback)
		{
			const uint64_t reqId = m_MediaPropRequestId.fetch_add(1, std::memory_order_acq_rel) + 1;
			RefreshMediaPropertiesAsync(session, reqId, m_Alive);
		}

		NotifyChanged();
	}
	catch (...)
	{
	}
}

void MediaController::UpdateTimeline(const Session &session)
{
	try
	{
		const auto tl = session.GetTimelineProperties();
		if (!tl)
		{
			return;
		}

		const int64_t startMs = DurationToMs(tl.StartTime());
		const int64_t endMs = DurationToMs(tl.EndTime());
		const int64_t posMs = DurationToMs(tl.Position());
		const int64_t durationMs = std::max<int64_t>(0, endMs - startMs);
		const auto lastUpdated = tl.LastUpdatedTime();
		const auto nowSteady = std::chrono::steady_clock::now();

		int64_t adjustedPos = std::max<int64_t>(0, posMs - startMs);
		if (durationMs > 0 || posMs > 0)
		{
			const auto nowWinrt = winrt::clock::now();
			if (lastUpdated.time_since_epoch().count() > 0 && nowWinrt >= lastUpdated)
			{
				const int64_t deltaMs = std::chrono::duration_cast<std::chrono::milliseconds>(nowWinrt - lastUpdated).count();
				const int64_t maxReasonableDelta = (durationMs > 0) ? (durationMs + 60000) : 600000;
				if (deltaMs >= 0 && deltaMs <= maxReasonableDelta)
				{
					{
						std::scoped_lock lock(m_Mutex);
						if (m_Session != session)
						{
							return;
						}
						if (m_State.IsPlaying)
						{
							adjustedPos += deltaMs;
						}
						if (durationMs > 0)
						{
							adjustedPos = std::min(adjustedPos, durationMs);
						}
						m_BasePositionMs = adjustedPos;
						m_BaseTimestamp = nowSteady;
						m_State.DurationMs = durationMs;
						m_HasSmtcTimeline = true;
					}
					NotifyChanged();
					return;
				}
			}

			{
				std::scoped_lock lock(m_Mutex);
				if (m_Session != session)
				{
					return;
				}
				if (durationMs > 0)
				{
					adjustedPos = std::min(adjustedPos, durationMs);
				}
				m_BasePositionMs = adjustedPos;
				m_BaseTimestamp = nowSteady;
				m_State.DurationMs = durationMs;
				m_HasSmtcTimeline = true;
			}
		}

		NotifyChanged();
	}
	catch (...)
	{
	}
}

void MediaController::TriggerLyricsFetch(const std::wstring &title, const std::wstring &artist, int64_t durationMs, bool needCover, int64_t neteaseSongId)
{
	// IMPORTANT: Caller must NOT hold m_Mutex because RequestLyrics may invoke callback synchronously on cache hit.
	const uint64_t expectedGen = m_ActiveLyricGen.fetch_add(1, std::memory_order_acq_rel) + 1;
	auto alive = m_Alive;
	m_LyricsProvider.RequestLyrics(title, artist, durationMs, needCover,
		[this, alive, expectedGen](uint64_t, LyricFetchResult res)
		{
			if (!alive->load(std::memory_order_acquire) || m_ActiveLyricGen.load(std::memory_order_acquire) != expectedGen)
			{
				return;
			}
			{
				std::scoped_lock lock(m_Mutex);
				if (m_ActiveLyricGen.load(std::memory_order_acquire) != expectedGen)
				{
					return;
				}
				m_State.Lyrics = std::move(res.Lyrics);
				m_State.LyricsVersion++;
				if (m_State.DurationMs <= 0 && res.DurationMs > 0)
				{
					m_State.DurationMs = res.DurationMs;
				}
				if (m_State.CoverBytes.empty() && !res.CoverBytes.empty())
				{
					m_State.CoverBytes = std::move(res.CoverBytes);
					m_State.CoverVersion++;
				}
			}
			NotifyChanged();
		},
		neteaseSongId);
}

winrt::fire_and_forget MediaController::RefreshMediaPropertiesAsync(Session session, uint64_t requestId, std::shared_ptr<std::atomic<bool>> alive)
{
	try
	{
		const auto props = co_await session.TryGetMediaPropertiesAsync();
		if (!alive->load(std::memory_order_acquire) || !props || m_MediaPropRequestId.load(std::memory_order_acquire) != requestId)
		{
			co_return;
		}

		std::wstring title(props.Title().c_str());
		std::wstring artist(props.Artist().c_str());
		std::wstring album(props.AlbumTitle().c_str());

		std::vector<uint8_t> coverBytes;
		try
		{
			if (const auto thumbRef = props.Thumbnail())
			{
				const auto stream = co_await thumbRef.OpenReadAsync();
				if (stream && stream.Size() > 0 && stream.Size() <= 4 * 1024 * 1024)
				{
					const uint32_t size = static_cast<uint32_t>(stream.Size());
					wss::Buffer buffer(size);
					const auto readBuf = co_await stream.ReadAsync(buffer, size, wss::InputStreamOptions::None);
					const uint32_t len = readBuf.Length();
					if (len > 0)
					{
						const auto reader = wss::DataReader::FromBuffer(readBuf);
						coverBytes.resize(len);
						reader.ReadBytes(coverBytes);
					}
				}
			}
		}
		catch (...)
		{
			coverBytes.clear();
		}

		if (!alive->load(std::memory_order_acquire) || m_MediaPropRequestId.load(std::memory_order_acquire) != requestId)
		{
			co_return;
		}

		bool trackChanged = false;
		bool needCover = false;
		int64_t fetchDurationMs = 0;

		{
			std::scoped_lock lock(m_Mutex);
			if (m_Session != session)
			{
				co_return;
			}

			trackChanged = (m_State.Title != title || m_State.Artist != artist);
			m_State.Title = title;
			m_State.Artist = artist;
			m_State.Album = album;
			const bool hasCover = !coverBytes.empty();
			needCover = !hasCover;
			m_State.CoverBytes = std::move(coverBytes);
			m_State.CoverVersion++;

			if (trackChanged)
			{
				m_State.TrackVersion++;
				m_State.Lyrics = {};
				m_State.LyricsVersion++;
				if (!m_HasSmtcTimeline)
				{
					m_BasePositionMs = 0;
					m_BaseTimestamp = std::chrono::steady_clock::now();
				}
				fetchDurationMs = m_State.DurationMs;
			}
		}

		if (trackChanged)
		{
			TriggerLyricsFetch(title, artist, fetchDurationMs, needCover);
		}

		UpdateTimeline(session);
		NotifyChanged();
	}
	catch (...)
	{
	}
}

bool MediaController::IsProcessPlayingAudio(const std::wstring &processNameLower)
{
	wil::com_ptr<IMMDeviceEnumerator> enumerator;
	if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(enumerator.put()))))
	{
		return false;
	}

	wil::com_ptr<IMMDeviceCollection> devices;
	if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, devices.put())) || !devices)
	{
		return false;
	}

	UINT deviceCount = 0;
	if (FAILED(devices->GetCount(&deviceCount)))
	{
		return false;
	}

	for (UINT d = 0; d < deviceCount; ++d)
	{
		wil::com_ptr<IMMDevice> device;
		if (FAILED(devices->Item(d, device.put())) || !device)
		{
			continue;
		}

		wil::com_ptr<IAudioSessionManager2> mgr;
		if (FAILED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, mgr.put_void())) || !mgr)
		{
			continue;
		}

		wil::com_ptr<IAudioSessionEnumerator> sessionEnum;
		if (FAILED(mgr->GetSessionEnumerator(sessionEnum.put())) || !sessionEnum)
		{
			continue;
		}

		int count = 0;
		if (FAILED(sessionEnum->GetCount(&count)))
		{
			continue;
		}

		for (int i = 0; i < count; ++i)
		{
			wil::com_ptr<IAudioSessionControl> ctrl;
			if (FAILED(sessionEnum->GetSession(i, ctrl.put())) || !ctrl)
			{
				continue;
			}

			AudioSessionState state = AudioSessionStateInactive;
			if (FAILED(ctrl->GetState(&state)) || state != AudioSessionStateActive)
			{
				continue;
			}

			wil::com_ptr<IAudioSessionControl2> ctrl2;
			if (FAILED(ctrl->QueryInterface(IID_PPV_ARGS(ctrl2.put()))) || !ctrl2)
			{
				continue;
			}

			DWORD pid = 0;
			if (FAILED(ctrl2->GetProcessId(&pid)) || pid == 0)
			{
				continue;
			}

			wil::unique_handle proc(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
			if (!proc)
			{
				continue;
			}

			wchar_t exePath[MAX_PATH] {};
			DWORD pathLen = MAX_PATH;
			if (QueryFullProcessImageNameW(proc.get(), 0, exePath, &pathLen))
			{
				std::wstring_view pathView(exePath, pathLen);
				const size_t slash = pathView.find_last_of(L"\\/");
				const std::wstring_view fileName = (slash == std::wstring_view::npos) ? pathView : pathView.substr(slash + 1);
				if (ToLower(fileName) == processNameLower)
				{
					return true;
				}
			}
		}
	}

	return false;
}

void MediaController::PollFallbackPlayers()
{
	// Skip fallback if SMTC (not fallback) currently owns an active playing session
	{
		std::scoped_lock lock(m_Mutex);
		if (!m_UsingFallbackPlayer && m_Session && m_State.HasSession && m_State.IsPlaying)
		{
			return;
		}
	}

	// Detect NetEase Cloud Music desktop window (OrpheusBrowserHost)
	HWND cmWnd = FindWindowW(L"OrpheusBrowserHost", nullptr);
	DWORD cmPid = 0;
	std::wstring rawTitle;
	if (cmWnd)
	{
		GetWindowThreadProcessId(cmWnd, &cmPid);
		wchar_t buf[512] {};
		const int len = GetWindowTextW(cmWnd, buf, 512);
		if (len > 0)
		{
			rawTitle.assign(buf, static_cast<size_t>(len));
		}
	}

	const std::wstring trimmed = Trim(rawTitle);
	const bool validTrackTitle = !trimmed.empty() && trimmed != L"网易云音乐" && trimmed != L"CloudMusic";

	if (!cmWnd || !validTrackTitle)
	{
		if (!cmWnd)
		{
			m_ElogTracker.Reset();
		}
		bool changed = false;
		{
			std::scoped_lock lock(m_Mutex);
			if (m_UsingFallbackPlayer)
			{
				m_UsingFallbackPlayer = false;
				m_FallbackSongId = 0;
				m_State.HasSession = false;
				m_State.IsPlaying = false;
				m_State.Title.clear();
				m_State.Artist.clear();
				m_State.CoverBytes.clear();
				m_State.Lyrics = {};
				m_State.DurationMs = 0;
				m_BasePositionMs = 0;
				m_State.TrackVersion++;
				m_State.CoverVersion++;
				m_State.LyricsVersion++;
				m_LyricsProvider.CancelPending();
				changed = true;
			}
		}
		if (changed)
		{
			NotifyChanged();
		}
		return;
	}

	// Parse "<Title> - <Artist>"
	std::wstring title = trimmed;
	std::wstring artist;
	const size_t sep = trimmed.rfind(L" - ");
	if (sep != std::wstring::npos && sep > 0 && sep + 3 < trimmed.size())
	{
		title = Trim(trimmed.substr(0, sep));
		artist = Trim(trimmed.substr(sep + 3));
	}

	const auto now = std::chrono::steady_clock::now();

	// Primary precision source for NetEase 3.x: cloudmusic.elog real-time playback log
	// Gives exact songId, duration, play/pause state, and millisecond position even on mid-song startup or seek!
	const bool hasElog = m_ElogTracker.Poll(cmPid);
	const NetEaseElogState elog = m_ElogTracker.State();
	const int64_t elogPosMs = hasElog ? m_ElogTracker.GetCurrentPositionMs() : 0;

	bool isAudioActive = false;
	if (hasElog)
	{
		isAudioActive = elog.IsPlaying;
	}
	else
	{
		bool needAudioCheck = (now - m_LastAudioCheck) >= std::chrono::milliseconds(350);
		{
			std::scoped_lock lock(m_Mutex);
			if (!m_UsingFallbackPlayer || m_State.Title != title || m_State.Artist != artist)
			{
				needAudioCheck = true;
			}
		}

		isAudioActive = m_CachedAudioActive;
		if (needAudioCheck)
		{
			isAudioActive = IsProcessPlayingAudio(L"cloudmusic.exe");
			m_CachedAudioActive = isAudioActive;
			m_LastAudioCheck = now;
		}
	}

	bool changed = false;
	bool shouldFetchLyrics = false;
	int64_t fetchDurationMs = 0;
	int64_t fetchSongId = 0;

	{
		std::scoped_lock lock(m_Mutex);
		// Re-check SMTC didn't take over while we probed
		if (!m_UsingFallbackPlayer && m_Session && m_State.HasSession && m_State.IsPlaying)
		{
			return;
		}

		// Do not enter fallback mode if NetEase Cloud Music is merely sitting idle/paused in the background
		if (!m_UsingFallbackPlayer && !isAudioActive)
		{
			return;
		}

		const bool wasAlreadyFallback = m_UsingFallbackPlayer;
		const int64_t newSongId = hasElog ? elog.SongId : 0;
		const bool songIdChanged = (newSongId > 0 && m_FallbackSongId != newSongId);
		const bool titleChanged = (m_State.Title != title || m_State.Artist != artist);
		// When elog already tracks an exact songId, a delayed window-title update for the same songId
		// should only refresh the displayed title/artist without wiping lyrics/cover or re-fetching.
		const bool trackChanged = !m_UsingFallbackPlayer ||
								  songIdChanged ||
								  (newSongId <= 0 && titleChanged);
		const bool playStateChanged = (m_State.IsPlaying != isAudioActive || !m_State.HasSession);

		// Keep exact millisecond sync with cloudmusic.elog across seeks, pauses, and mid-song startup
		bool posResynced = false;
		if (!trackChanged && hasElog && m_UsingFallbackPlayer)
		{
			int64_t curEstimate = m_BasePositionMs;
			if (m_State.IsPlaying && m_BaseTimestamp.time_since_epoch().count() > 0)
			{
				curEstimate += std::chrono::duration_cast<std::chrono::milliseconds>(now - m_BaseTimestamp).count();
			}
			if (std::abs(curEstimate - elogPosMs) > 250)
			{
				m_BasePositionMs = elogPosMs;
				m_BaseTimestamp = now;
				posResynced = true;
			}
			if (elog.DurationMs > 0 && m_State.DurationMs != elog.DurationMs)
			{
				m_State.DurationMs = elog.DurationMs;
				posResynced = true;
			}
		}
		else if (!trackChanged && !hasElog && m_UsingFallbackPlayer && m_State.IsPlaying && isAudioActive && m_State.DurationMs > 0)
		{
			// Single-song repeat fallback when elog is unavailable
			const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_BaseTimestamp).count();
			if (m_BasePositionMs + elapsed > m_State.DurationMs + 1200)
			{
				m_BasePositionMs = 250;
				m_BaseTimestamp = now;
				posResynced = true;
			}
		}

		if (trackChanged || titleChanged || playStateChanged || posResynced)
		{
			m_UsingFallbackPlayer = true;
			m_State.HasSession = true;
			m_State.CanPrevious = true;
			m_State.CanNext = true;
			m_State.CanPlayPause = true;

			if (trackChanged)
			{
				m_FallbackSongId = newSongId;
				m_State.Title = title;
				m_State.Artist = artist;
				m_State.Album.clear();
				m_State.CoverBytes.clear();
				m_State.Lyrics = {};
				m_State.DurationMs = (hasElog && elog.DurationMs > 0) ? elog.DurationMs : 0;
				m_BasePositionMs = hasElog ? elogPosMs : (wasAlreadyFallback ? 250 : 0);
				m_BaseTimestamp = now;
				m_HasSmtcTimeline = hasElog;
				m_State.TrackVersion++;
				m_State.CoverVersion++;
				m_State.LyricsVersion++;
				shouldFetchLyrics = true;
				fetchDurationMs = m_State.DurationMs;
				fetchSongId = newSongId;
			}
			else
			{
				if (titleChanged)
				{
					m_State.Title = title;
					m_State.Artist = artist;
				}
				if (playStateChanged)
				{
					if (hasElog)
					{
						m_BasePositionMs = elogPosMs;
						m_BaseTimestamp = now;
						if (!isAudioActive)
						{
							m_State.LastPausedTime = now;
						}
					}
					else
					{
						if (m_State.IsPlaying && !isAudioActive)
						{
							const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_BaseTimestamp).count();
							m_BasePositionMs = std::max<int64_t>(0, m_BasePositionMs + elapsed);
							m_BaseTimestamp = now;
							m_State.LastPausedTime = now;
						}
						else if (!m_State.IsPlaying && isAudioActive)
						{
							m_BaseTimestamp = now;
						}
					}
				}
			}

			m_State.IsPlaying = isAudioActive;
			if (!isAudioActive && m_State.LastPausedTime.time_since_epoch().count() == 0)
			{
				m_State.LastPausedTime = now;
			}
			changed = true;
		}
	}

	// Trigger lyrics fetch strictly outside m_Mutex to prevent recursive lock on synchronous cache hits
	if (shouldFetchLyrics)
	{
		TriggerLyricsFetch(title, artist, fetchDurationMs, true, fetchSongId);
	}

	if (changed)
	{
		NotifyChanged();
	}
}

void MediaController::SendMediaKey(WORD vk) noexcept
{
	INPUT inputs[2] {};
	inputs[0].type = INPUT_KEYBOARD;
	inputs[0].ki.wVk = vk;
	inputs[1].type = INPUT_KEYBOARD;
	inputs[1].ki.wVk = vk;
	inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
	SendInput(2, inputs, sizeof(INPUT));
}

MediaSnapshot MediaController::GetSnapshot() const
{
	std::scoped_lock lock(m_Mutex);
	MediaSnapshot snap = m_State;
	snap.PositionMs = m_BasePositionMs;
	if (m_State.HasSession && m_State.IsPlaying && m_BaseTimestamp.time_since_epoch().count() > 0)
	{
		const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_BaseTimestamp).count();
		snap.PositionMs = std::max<int64_t>(0, m_BasePositionMs + elapsed);
		if (snap.DurationMs > 0)
		{
			snap.PositionMs = std::min(snap.PositionMs, snap.DurationMs);
		}
	}
	return snap;
}

int64_t MediaController::GetCurrentPositionMs() const
{
	std::scoped_lock lock(m_Mutex);
	int64_t pos = m_BasePositionMs;
	if (m_State.HasSession && m_State.IsPlaying && m_BaseTimestamp.time_since_epoch().count() > 0)
	{
		const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_BaseTimestamp).count();
		pos = std::max<int64_t>(0, m_BasePositionMs + elapsed);
		if (m_State.DurationMs > 0)
		{
			pos = std::min(pos, m_State.DurationMs);
		}
	}
	return pos;
}

void MediaController::TogglePlayPause()
{
	Session s { nullptr };
	bool fallback = false;
	{
		std::scoped_lock lock(m_Mutex);
		s = m_Session;
		fallback = m_UsingFallbackPlayer;
	}
	if (s && !fallback)
	{
		try { s.TryTogglePlayPauseAsync(); } catch (...) {}
	}
	else if (fallback)
	{
		if (s)
		{
			if (HWND cm = FindWindowW(L"OrpheusBrowserHost", nullptr))
			{
				PostMessageW(cm, WM_APPCOMMAND, reinterpret_cast<WPARAM>(cm), MAKELPARAM(0, APPCOMMAND_MEDIA_PLAY_PAUSE));
				return;
			}
		}
		SendMediaKey(VK_MEDIA_PLAY_PAUSE);
	}
}

void MediaController::NextTrack()
{
	Session s { nullptr };
	bool fallback = false;
	{
		std::scoped_lock lock(m_Mutex);
		s = m_Session;
		fallback = m_UsingFallbackPlayer;
	}
	if (s && !fallback)
	{
		try { s.TrySkipNextAsync(); } catch (...) {}
	}
	else if (fallback)
	{
		if (s)
		{
			if (HWND cm = FindWindowW(L"OrpheusBrowserHost", nullptr))
			{
				PostMessageW(cm, WM_APPCOMMAND, reinterpret_cast<WPARAM>(cm), MAKELPARAM(0, APPCOMMAND_MEDIA_NEXTTRACK));
				return;
			}
		}
		SendMediaKey(VK_MEDIA_NEXT_TRACK);
	}
}

void MediaController::PreviousTrack()
{
	Session s { nullptr };
	bool fallback = false;
	{
		std::scoped_lock lock(m_Mutex);
		s = m_Session;
		fallback = m_UsingFallbackPlayer;
	}
	if (s && !fallback)
	{
		try { s.TrySkipPreviousAsync(); } catch (...) {}
	}
	else if (fallback)
	{
		if (s)
		{
			if (HWND cm = FindWindowW(L"OrpheusBrowserHost", nullptr))
			{
				PostMessageW(cm, WM_APPCOMMAND, reinterpret_cast<WPARAM>(cm), MAKELPARAM(0, APPCOMMAND_MEDIA_PREVIOUSTRACK));
				return;
			}
		}
		SendMediaKey(VK_MEDIA_PREV_TRACK);
	}
}

void MediaController::NotifyChanged()
{
	if (m_OnStateChanged && m_Alive->load(std::memory_order_acquire))
	{
		m_OnStateChanged();
	}
}
