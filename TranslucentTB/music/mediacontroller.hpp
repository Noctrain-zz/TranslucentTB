#pragma once
#include "arch.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "winrt.hpp"
#include "undefgetcurrenttime.h"
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Control.h>
#include "redefgetcurrenttime.h"

#include "lyricsprovider.hpp"
#include "neteaseelog.hpp"

struct MediaSnapshot {
	bool HasSession = false;
	bool IsPlaying = false;
	bool CanPrevious = false;
	bool CanNext = false;
	bool CanPlayPause = false;

	std::wstring Title;
	std::wstring Artist;
	std::wstring Album;

	uint64_t TrackVersion = 0;
	uint64_t CoverVersion = 0;
	std::vector<uint8_t> CoverBytes;

	int64_t DurationMs = 0;
	int64_t PositionMs = 0;

	uint64_t LyricsVersion = 0;
	LyricTrack Lyrics;

	std::chrono::steady_clock::time_point LastPausedTime {};
};

class MediaController final {
public:
	using StateChangedCallback = std::function<void()>;

	explicit MediaController(StateChangedCallback onStateChanged);
	~MediaController();

	MediaController(const MediaController &) = delete;
	MediaController &operator=(const MediaController &) = delete;

	void Start();
	void Stop();

	// Periodically called on UI thread to detect desktop players (e.g. NetEase Cloud Music) when SMTC is unavailable.
	void PollFallbackPlayers();

	MediaSnapshot GetSnapshot() const;
	int64_t GetCurrentPositionMs() const;

	void TogglePlayPause();
	void NextTrack();
	void PreviousTrack();

private:
	using SessionManager = winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSessionManager;
	using Session = winrt::Windows::Media::Control::GlobalSystemMediaTransportControlsSession;

	winrt::fire_and_forget InitAsync(std::shared_ptr<std::atomic<bool>> alive);
	void RefreshActiveSession();
	void AttachSession(const Session &session);
	void DetachSession();
	void UpdatePlaybackInfo(const Session &session);
	void UpdateTimeline(const Session &session);
	winrt::fire_and_forget RefreshMediaPropertiesAsync(Session session, uint64_t requestId, std::shared_ptr<std::atomic<bool>> alive);
	void TriggerLyricsFetch(const std::wstring &title, const std::wstring &artist, int64_t durationMs, bool needCover, int64_t neteaseSongId = 0);
	static bool IsProcessPlayingAudio(const std::wstring &processNameLower);
	static void SendMediaKey(WORD vk) noexcept;
	void NotifyChanged();

	StateChangedCallback m_OnStateChanged;
	LyricsProvider m_LyricsProvider;

	std::shared_ptr<std::atomic<bool>> m_Alive;
	std::atomic<uint64_t> m_MediaPropRequestId { 0 };

	mutable std::mutex m_Mutex;
	SessionManager m_Manager { nullptr };
	Session m_Session { nullptr };
	bool m_UsingFallbackPlayer = false;

	SessionManager::SessionsChanged_revoker m_SessionsChangedRevoker;
	SessionManager::CurrentSessionChanged_revoker m_CurrentSessionChangedRevoker;

	Session::MediaPropertiesChanged_revoker m_MediaPropsRevoker;
	Session::PlaybackInfoChanged_revoker m_PlaybackInfoRevoker;
	Session::TimelinePropertiesChanged_revoker m_TimelineRevoker;

	// Protected by m_Mutex
	MediaSnapshot m_State;
	int64_t m_BasePositionMs = 0;
	std::chrono::steady_clock::time_point m_BaseTimestamp {};
	bool m_HasSmtcTimeline = false;
	std::atomic<uint64_t> m_ActiveLyricGen { 0 };

	// Cached WASAPI & elog state for NetEase Cloud Music fallback
	NetEaseElogTracker m_ElogTracker;
	int64_t m_FallbackSongId = 0;
	std::chrono::steady_clock::time_point m_LastAudioCheck {};
	bool m_CachedAudioActive = false;
};
