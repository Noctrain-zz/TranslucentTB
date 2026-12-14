#include "musicwidgetwindow.hpp"

#include <algorithm>
#include <cmath>
#include <dwmapi.h>
#include <shellapi.h>
#include <windowsx.h>

#include "constants.hpp"
#include "../managers/configmanager.hpp"

namespace {
	constexpr wchar_t MUSIC_WIDGET_CLASS[] = L"TTB_MusicWidgetWindow";

	constexpr UINT CMD_PLAY_PAUSE = 1001;
	constexpr UINT CMD_PREV_TRACK = 1002;
	constexpr UINT CMD_NEXT_TRACK = 1003;
	constexpr UINT CMD_TOGGLE_LYRICS = 1004;
	constexpr UINT CMD_LYRICS_EARLIER = 1005;
	constexpr UINT CMD_LYRICS_LATER = 1006;
	constexpr UINT CMD_LYRICS_RESET_OFFSET = 1007;
	constexpr UINT CMD_OPEN_SETTINGS = 1008;
	constexpr UINT CMD_HIDE_WIDGET = 1009;

	float EaseOutCubic(float t) noexcept
	{
		t = std::clamp(t, 0.0f, 1.0f);
		const float inv = 1.0f - t;
		return 1.0f - inv * inv * inv;
	}

	float MoveTowards(float current, float target, float maxDelta) noexcept
	{
		if (current < target)
		{
			return std::min(current + maxDelta, target);
		}
		return std::max(current - maxDelta, target);
	}
}

MusicWidgetWindow::MusicWidgetWindow(HINSTANCE hInstance, ConfigManager &configManager)
	: MessageWindow(
		  MUSIC_WIDGET_CLASS,
		  L"TranslucentTB Music Widget",
		  hInstance,
		  WS_POPUP,
		  WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST),
	  m_ConfigManager(configManager),
	  m_Config(configManager.GetConfig().MusicWidget),
	  m_TaskbarCreatedMsg(RegisterWindowMessageW(L"TaskbarCreated")),
	  m_LastTick(std::chrono::steady_clock::now()),
	  m_LastSlowCheck(std::chrono::steady_clock::now()),
	  m_IsChineseLocale(PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_CHINESE)
{
	InitGraphics();

	m_Media = std::make_unique<MediaController>([hwnd = handle()]()
	{
		if (hwnd && IsWindow(hwnd))
		{
			PostMessageW(hwnd, WM_APP_MEDIA_UPDATED, 0, 0);
		}
	});
	m_Media->Start();

	UpdateAnchorAndZOrder(true);
	SetTimer(handle(), TIMER_SLOW_ID, 250, nullptr);
}

MusicWidgetWindow::~MusicWidgetWindow()
{
	Shutdown();
}

void MusicWidgetWindow::Shutdown()
{
	if (m_IsShuttingDown)
	{
		return;
	}
	m_IsShuttingDown = true;

	if (valid())
	{
		KillTimer(handle(), TIMER_TICK_ID);
		KillTimer(handle(), TIMER_SLOW_ID);
		ShowWindow(handle(), SW_HIDE);
	}

	if (m_Media)
	{
		m_Media->Stop();
		m_Media.reset();
	}

	m_CoverBitmap.reset();
	m_SolidBrush.reset();
	m_PrimaryFont.reset();
	m_SecondaryFont.reset();
	m_RenderTarget.reset();
	m_WicFactory.reset();
	m_DWriteFactory.reset();
	m_D2DFactory.reset();

	if (m_MemDC && m_OldBitmap)
	{
		SelectObject(m_MemDC.get(), m_OldBitmap);
		m_OldBitmap = nullptr;
	}
	m_DibBitmap.reset();
	m_MemDC.reset();
}

void MusicWidgetWindow::ConfigurationChanged()
{
	m_Config = m_ConfigManager.GetConfig().MusicWidget;
	m_RenderDirty = true;
	UpdateAnchorAndZOrder(true);
	TickAnimation();
}

void MusicWidgetWindow::RecreateRenderTarget()
{
	m_CoverBitmap.reset();
	m_SolidBrush.reset();
	m_RenderTarget.reset();
	m_DecodedCoverVersion = 0;

	if (m_D2DFactory)
	{
		const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
			D2D1_RENDER_TARGET_TYPE_DEFAULT,
			D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
			96.0f,
			96.0f,
			D2D1_RENDER_TARGET_USAGE_NONE,
			D2D1_FEATURE_LEVEL_DEFAULT);
		if (SUCCEEDED(m_D2DFactory->CreateDCRenderTarget(&props, m_RenderTarget.put())) && m_RenderTarget)
		{
			m_RenderTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
			m_RenderTarget->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), m_SolidBrush.put());
		}
	}
}

ID2D1SolidColorBrush *MusicWidgetWindow::UseSolidBrush(const D2D1_COLOR_F &color) noexcept
{
	if (!m_SolidBrush && m_RenderTarget)
	{
		m_RenderTarget->CreateSolidColorBrush(color, m_SolidBrush.put());
		return m_SolidBrush.get();
	}
	if (m_SolidBrush)
	{
		m_SolidBrush->SetColor(color);
	}
	return m_SolidBrush.get();
}

void MusicWidgetWindow::InitGraphics()
{
	D2D1_FACTORY_OPTIONS opts {};
	D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), &opts, m_D2DFactory.put_void());
	DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown **>(m_DWriteFactory.put()));
	CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(m_WicFactory.put()));

	RecreateRenderTarget();

	const UINT dpi = GetDpiForWindow(handle());
	m_DpiScale = (dpi > 0) ? (static_cast<float>(dpi) / 96.0f) : 1.0f;
	RebuildTextFormats(m_DpiScale);
}

void MusicWidgetWindow::RebuildTextFormats(float dpiScale)
{
	if (!m_DWriteFactory)
	{
		return;
	}

	m_PrimaryFont.reset();
	m_SecondaryFont.reset();

	// Note: DC render target uses 96 DPI (pixel coords), so we scale font sizes by dpiScale directly.
	m_DWriteFactory->CreateTextFormat(
		L"Microsoft YaHei UI",
		nullptr,
		DWRITE_FONT_WEIGHT_SEMI_BOLD,
		DWRITE_FONT_STYLE_NORMAL,
		DWRITE_FONT_STRETCH_NORMAL,
		13.0f * dpiScale,
		L"zh-CN",
		m_PrimaryFont.put());

	if (m_PrimaryFont)
	{
		m_PrimaryFont->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
		m_PrimaryFont->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
	}

	m_DWriteFactory->CreateTextFormat(
		L"Microsoft YaHei UI",
		nullptr,
		DWRITE_FONT_WEIGHT_NORMAL,
		DWRITE_FONT_STYLE_NORMAL,
		DWRITE_FONT_STRETCH_NORMAL,
		10.5f * dpiScale,
		L"zh-CN",
		m_SecondaryFont.put());

	if (m_SecondaryFont)
	{
		m_SecondaryFont->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
		m_SecondaryFont->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

		wil::com_ptr<IDWriteInlineObject> ellipsis;
		if (SUCCEEDED(m_DWriteFactory->CreateEllipsisTrimmingSign(m_SecondaryFont.get(), ellipsis.put())))
		{
			DWRITE_TRIMMING trimming { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
			m_SecondaryFont->SetTrimming(&trimming, ellipsis.get());
		}
	}
}

void MusicWidgetWindow::EnsureBackBuffer(int widthPx, int heightPx)
{
	if (widthPx <= 0 || heightPx <= 0)
	{
		return;
	}
	if (m_MemDC && m_DibBitmap && m_BufWidth == widthPx && m_BufHeight == heightPx)
	{
		return;
	}

	if (m_MemDC && m_OldBitmap)
	{
		SelectObject(m_MemDC.get(), m_OldBitmap);
		m_OldBitmap = nullptr;
	}
	m_DibBitmap.reset();
	m_MemDC.reset();

	HDC screenDc = GetDC(nullptr);
	m_MemDC.reset(CreateCompatibleDC(screenDc));
	ReleaseDC(nullptr, screenDc);

	BITMAPINFO bmi {};
	bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bmi.bmiHeader.biWidth = widthPx;
	bmi.bmiHeader.biHeight = -heightPx; // top-down DIB
	bmi.bmiHeader.biPlanes = 1;
	bmi.bmiHeader.biBitCount = 32;
	bmi.bmiHeader.biCompression = BI_RGB;

	void *bits = nullptr;
	m_DibBitmap.reset(CreateDIBSection(m_MemDC.get(), &bmi, DIB_RGB_COLORS, &bits, nullptr, 0));
	if (m_MemDC && m_DibBitmap)
	{
		m_OldBitmap = static_cast<HBITMAP>(SelectObject(m_MemDC.get(), m_DibBitmap.get()));
		m_BufWidth = widthPx;
		m_BufHeight = heightPx;
	}
}

void MusicWidgetWindow::DecodeCoverBitmap(const std::vector<uint8_t> &bytes)
{
	m_CoverBitmap.reset();
	if (bytes.empty() || !m_WicFactory || !m_RenderTarget)
	{
		return;
	}

	wil::com_ptr<IWICStream> stream;
	if (FAILED(m_WicFactory->CreateStream(stream.put())))
	{
		return;
	}
	if (FAILED(stream->InitializeFromMemory(const_cast<BYTE *>(bytes.data()), static_cast<DWORD>(bytes.size()))))
	{
		return;
	}

	wil::com_ptr<IWICBitmapDecoder> decoder;
	if (FAILED(m_WicFactory->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnLoad, decoder.put())))
	{
		return;
	}

	wil::com_ptr<IWICBitmapFrameDecode> frame;
	if (FAILED(decoder->GetFrame(0, frame.put())))
	{
		return;
	}

	wil::com_ptr<IWICFormatConverter> converter;
	if (FAILED(m_WicFactory->CreateFormatConverter(converter.put())))
	{
		return;
	}

	if (FAILED(converter->Initialize(
			frame.get(),
			GUID_WICPixelFormat32bppPBGRA,
			WICBitmapDitherTypeNone,
			nullptr,
			0.0f,
			WICBitmapPaletteTypeCustom)))
	{
		return;
	}

	m_RenderTarget->CreateBitmapFromWicBitmap(converter.get(), nullptr, m_CoverBitmap.put());
}

void MusicWidgetWindow::UpdateAnchorAndZOrder(bool forceMove)
{
	if (!valid())
	{
		return;
	}

	HWND taskbar = FindWindowW(TASKBAR.c_str(), nullptr);
	if (!taskbar || !IsWindowVisible(taskbar))
	{
		return;
	}

	RECT tbRect {};
	if (!GetWindowRect(taskbar, &tbRect))
	{
		return;
	}

	const int tbWidth = tbRect.right - tbRect.left;
	const int tbHeight = tbRect.bottom - tbRect.top;
	if (tbWidth <= 0 || tbHeight <= 0)
	{
		return;
	}

	const UINT dpi = GetDpiForWindow(taskbar);
	const float newScale = (dpi > 0) ? (static_cast<float>(dpi) / 96.0f) : 1.0f;
	if (std::abs(newScale - m_DpiScale) > 0.01f)
	{
		m_DpiScale = newScale;
		RebuildTextFormats(m_DpiScale);
	}

	const int marginPx = static_cast<int>(std::round(static_cast<float>(m_Config.LeftMargin) * m_DpiScale));
	const int desiredWidthPx = static_cast<int>(std::round(static_cast<float>(m_Config.Width) * m_DpiScale));
	// Never intrude into the center third of the taskbar where Windows 11 centered icons live
	const int maxSafeWidth = std::max(static_cast<int>(200.0f * m_DpiScale), (tbWidth / 3) - marginPx);
	const int widthPx = std::min(desiredWidthPx, maxSafeWidth);
	const int heightPx = tbHeight;
	const int xPx = tbRect.left + marginPx;
	const int yPx = tbRect.top;

	const bool geomChanged = (xPx != m_WinX || yPx != m_WinY || widthPx != m_WinW || heightPx != m_WinH);
	m_WinX = xPx;
	m_WinY = yPx;
	m_WinW = widthPx;
	m_WinH = heightPx;

	if (m_WindowShown && (forceMove || geomChanged))
	{
		SetWindowPos(
			handle(),
			HWND_TOPMOST,
			m_WinX,
			m_WinY,
			m_WinW,
			m_WinH,
			SWP_NOACTIVATE | SWP_NOOWNERZORDER);
	}
	else if (m_WindowShown)
	{
		// Only re-assert topmost if Shell_TrayWnd itself moved above us, so Start menu / popups stay on top
		bool taskbarAboveUs = false;
		for (HWND prev = GetWindow(handle(), GW_HWNDPREV); prev != nullptr; prev = GetWindow(prev, GW_HWNDPREV))
		{
			if (prev == taskbar)
			{
				taskbarAboveUs = true;
				break;
			}
		}
		if (taskbarAboveUs)
		{
			SetWindowPos(
				handle(),
				HWND_TOPMOST,
				0,
				0,
				0,
				0,
				SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
		}
	}
}

bool MusicWidgetWindow::IsFullscreenActive() const
{
	if (!m_Config.HideOnFullscreen)
	{
		return false;
	}

	QUERY_USER_NOTIFICATION_STATE state = QUNS_ACCEPTS_NOTIFICATIONS;
	if (SUCCEEDED(SHQueryUserNotificationState(&state)))
	{
		if (state == QUNS_RUNNING_D3D_FULL_SCREEN || state == QUNS_PRESENTATION_MODE)
		{
			return true;
		}
	}

	// Also detect borderless fullscreen video/games on the primary monitor
	HWND fg = GetForegroundWindow();
	if (!fg || fg == handle())
	{
		return false;
	}

	HWND taskbar = FindWindowW(TASKBAR.c_str(), nullptr);
	if (fg == taskbar || fg == GetDesktopWindow() || fg == GetShellWindow())
	{
		return false;
	}

	wchar_t cls[64] {};
	if (GetClassNameW(fg, cls, 64) > 0)
	{
		if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 || wcscmp(cls, L"Shell_TrayWnd") == 0)
		{
			return false;
		}
	}

	if (!IsWindowVisible(fg) || IsIconic(fg))
	{
		return false;
	}

	DWORD cloaked = 0;
	if (SUCCEEDED(DwmGetWindowAttribute(fg, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0)
	{
		return false;
	}

	HMONITOR primaryMon = MonitorFromWindow(taskbar ? taskbar : handle(), MONITOR_DEFAULTTOPRIMARY);
	HMONITOR fgMon = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
	if (fgMon != primaryMon)
	{
		return false;
	}

	MONITORINFO mi { sizeof(MONITORINFO) };
	RECT fgRect {};
	if (GetMonitorInfoW(primaryMon, &mi) && GetWindowRect(fg, &fgRect))
	{
		if (fgRect.left <= mi.rcMonitor.left &&
			fgRect.top <= mi.rcMonitor.top &&
			fgRect.right >= mi.rcMonitor.right &&
			fgRect.bottom >= mi.rcMonitor.bottom)
		{
			return true;
		}
	}

	return false;
}

bool MusicWidgetWindow::ShouldBeVisible(std::chrono::steady_clock::time_point now) const
{
	if (m_IsShuttingDown || !m_Config.Enabled)
	{
		return false;
	}

	if (m_FullscreenCached)
	{
		return false;
	}

	HWND taskbar = FindWindowW(TASKBAR.c_str(), nullptr);
	if (!taskbar || !IsWindowVisible(taskbar))
	{
		return false;
	}

	// Check if taskbar is auto-hidden offscreen
	RECT tbRect {};
	if (GetWindowRect(taskbar, &tbRect))
	{
		HMONITOR mon = MonitorFromWindow(taskbar, MONITOR_DEFAULTTOPRIMARY);
		MONITORINFO mi { sizeof(MONITORINFO) };
		if (GetMonitorInfoW(mon, &mi))
		{
			if (tbRect.top >= mi.rcMonitor.bottom - 4)
			{
				return false;
			}
		}
	}

	if (!m_Snapshot.HasSession || (m_Snapshot.Title.empty() && m_Snapshot.Artist.empty()))
	{
		return false;
	}

	if (!m_Config.HideWhenIdle)
	{
		return true;
	}

	if (m_Snapshot.IsPlaying || m_IsHovered)
	{
		return true;
	}

	if (m_Snapshot.LastPausedTime.time_since_epoch().count() > 0)
	{
		const auto pausedSecs = std::chrono::duration_cast<std::chrono::seconds>(now - m_Snapshot.LastPausedTime).count();
		return pausedSecs < m_Config.IdleTimeoutSeconds;
	}

	return false;
}

void MusicWidgetWindow::TickAnimation()
{
	if (m_IsShuttingDown || !valid())
	{
		return;
	}

	const auto now = std::chrono::steady_clock::now();
	const float dt = std::clamp(std::chrono::duration<float>(now - m_LastTick).count(), 0.0f, 0.1f);
	m_LastTick = now;

	if (std::chrono::duration_cast<std::chrono::milliseconds>(now - m_LastSlowCheck).count() >= 250)
	{
		m_LastSlowCheck = now;
		m_FullscreenCached = IsFullscreenActive();
		UpdateAnchorAndZOrder(false);
	}

	if (m_Media && std::chrono::duration_cast<std::chrono::milliseconds>(now - m_LastFallbackPoll).count() >= 80)
	{
		m_LastFallbackPoll = now;
		m_Media->PollFallbackPlayers();
	}

	// Refresh live position & active lyric line
	if (m_Media)
	{
		m_Snapshot.PositionMs = m_Media->GetCurrentPositionMs();
	}

	std::wstring desiredPrimary;
	bool showingSyncedLyric = false;
	int64_t lineStartMs = 0;
	int64_t lineEndMs = 0;

	if (m_Config.ShowLyrics && m_Snapshot.Lyrics.HasSynced)
	{
		const auto info = LyricsProvider::GetActiveLineInfo(m_Snapshot.Lyrics, m_Snapshot.PositionMs, m_Config.LyricsOffsetMs);
		if (!info.Text.empty())
		{
			desiredPrimary = info.Text;
			showingSyncedLyric = true;
			lineStartMs = info.StartMs;
			lineEndMs = info.EndMs;
			m_LastLyricIndex = info.Index;
		}
		else
		{
			desiredPrimary = m_Snapshot.Title;
			m_LastLyricIndex = static_cast<size_t>(-1);
		}
	}
	else
	{
		desiredPrimary = m_Snapshot.Title;
		m_LastLyricIndex = static_cast<size_t>(-1);
	}

	m_ShowingSyncedLyric = showingSyncedLyric;
	m_CurrentLyricStartMs = lineStartMs;
	m_CurrentLyricEndMs = lineEndMs;

	bool needsRender = false;
	if (desiredPrimary != m_CurrentPrimaryText)
	{
		m_PreviousPrimaryText = m_CurrentPrimaryText;
		m_PreviousMarqueeOffset = m_MarqueeOffset;
		m_CurrentPrimaryText = desiredPrimary;
		m_LyricTransition = 0.0f;
		m_MarqueeOffset = 0.0f;
		m_MarqueePauseTimer = 0.8f;
		m_MarqueeWaitingEnd = false;
		needsRender = true;
	}

	const bool wantVisible = ShouldBeVisible(now);
	const float targetVis = wantVisible ? 1.0f : 0.0f;
	const float targetHover = (wantVisible && m_IsHovered) ? 1.0f : 0.0f;

	const float prevVis = m_VisibleAlpha;
	const float prevHover = m_HoverAlpha;
	const float prevTrans = m_LyricTransition;

	m_VisibleAlpha = MoveTowards(m_VisibleAlpha, targetVis, dt * 4.5f);
	m_HoverAlpha = MoveTowards(m_HoverAlpha, targetHover, dt * 6.0f);
	m_LyricTransition = MoveTowards(m_LyricTransition, 1.0f, dt * 5.5f);

	if (m_VisibleAlpha != prevVis || m_HoverAlpha != prevHover || m_LyricTransition != prevTrans)
	{
		needsRender = true;
	}

	// Compute smooth horizontal lyric/title flow when text overflows available width
	bool marqueeActive = false;
	if (m_VisibleAlpha > 0.01f && m_PrimaryFont && m_DWriteFactory && !m_CurrentPrimaryText.empty())
	{
		const D2D1_RECT_F pill = GetPillRect();
		const float coverSize = 32.0f * m_DpiScale;
		const float textLeft = pill.left + 6.0f * m_DpiScale + coverSize + 10.0f * m_DpiScale;
		const float controlsWidth = (86.0f * m_DpiScale) * EaseOutCubic(m_HoverAlpha);
		const float textRight = pill.right - 10.0f * m_DpiScale - controlsWidth;
		const float availWidth = std::max(20.0f, textRight - textLeft);

		wil::com_ptr<IDWriteTextLayout> layout;
		if (SUCCEEDED(m_DWriteFactory->CreateTextLayout(
				m_CurrentPrimaryText.c_str(),
				static_cast<UINT32>(m_CurrentPrimaryText.size()),
				m_PrimaryFont.get(),
				4096.0f,
				24.0f * m_DpiScale,
				layout.put())))
		{
			DWRITE_TEXT_METRICS metrics {};
			if (SUCCEEDED(layout->GetMetrics(&metrics)) && metrics.width > availWidth + 4.0f)
			{
				marqueeActive = true;
				const float maxOffset = metrics.width - availWidth + 10.0f * m_DpiScale;
				if (m_ShowingSyncedLyric && m_CurrentLyricEndMs > m_CurrentLyricStartMs)
				{
					// Duration-paced lyric scrolling: smoothly flows across the line in sync with singing progress
					const float lineDur = static_cast<float>(std::clamp<int64_t>(m_CurrentLyricEndMs - m_CurrentLyricStartMs, 1200, 12000));
					const float elapsedInLine = static_cast<float>((m_Snapshot.PositionMs + 250 + m_Config.LyricsOffsetMs) - m_CurrentLyricStartMs);
					const float rawProg = std::clamp(elapsedInLine / lineDur, 0.0f, 1.0f);
					// Hold start briefly (10%), glide smoothly across 10% -> 80%, hold end cleanly (20%)
					const float scrollT = std::clamp((rawProg - 0.10f) / 0.70f, 0.0f, 1.0f);
					// Smoothstep easing for silky flow
					const float easedT = scrollT * scrollT * (3.0f - 2.0f * scrollT);
					const float targetOffset = maxOffset * easedT;
					const float prevOffset = m_MarqueeOffset;
					m_MarqueeOffset += (targetOffset - m_MarqueeOffset) * std::min(1.0f, dt * 12.0f);
					if (std::abs(m_MarqueeOffset - prevOffset) > 0.1f)
					{
						needsRender = true;
					}
				}
				else
				{
					// Non-lyric title marquee
					if (m_MarqueePauseTimer > 0.0f)
					{
						m_MarqueePauseTimer -= dt;
						if (m_MarqueePauseTimer <= 0.0f && m_MarqueeWaitingEnd)
						{
							m_MarqueeOffset = 0.0f;
							m_MarqueeWaitingEnd = false;
							m_MarqueePauseTimer = 0.8f;
							needsRender = true;
						}
					}
					else
					{
						m_MarqueeOffset += (48.0f * m_DpiScale) * dt;
						if (m_MarqueeOffset >= maxOffset)
						{
							m_MarqueeOffset = maxOffset;
							m_MarqueeWaitingEnd = true;
							m_MarqueePauseTimer = 1.0f;
						}
						needsRender = true;
					}
				}
			}
			else if (m_MarqueeOffset != 0.0f)
			{
				m_MarqueeOffset = 0.0f;
				needsRender = true;
			}
		}
	}

	// Keep slow timer snappy (60ms) while playing so lyric switches never lag behind vocals
	const UINT desiredSlowMs = (m_Snapshot.IsPlaying && wantVisible) ? 60u : 250u;
	if (desiredSlowMs != m_SlowTimerIntervalMs)
	{
		m_SlowTimerIntervalMs = desiredSlowMs;
		SetTimer(handle(), TIMER_SLOW_ID, m_SlowTimerIntervalMs, nullptr);
	}

	const bool isAnimating = (m_VisibleAlpha != targetVis) ||
							 (m_HoverAlpha != targetHover) ||
							 (m_LyricTransition < 1.0f) ||
							 (marqueeActive && m_VisibleAlpha > 0.01f);

	if (isAnimating && !m_HighFreqTimerActive)
	{
		SetTimer(handle(), TIMER_TICK_ID, 16, nullptr);
		m_HighFreqTimerActive = true;
	}
	else if (!isAnimating && m_HighFreqTimerActive)
	{
		KillTimer(handle(), TIMER_TICK_ID);
		m_HighFreqTimerActive = false;
	}

	if (m_VisibleAlpha <= 0.005f && !wantVisible)
	{
		if (m_WindowShown)
		{
			ShowWindow(handle(), SW_HIDE);
			m_WindowShown = false;
		}
		return;
	}

	if (!m_WindowShown)
	{
		UpdateAnchorAndZOrder(true);
		RenderFrame();
		SetWindowPos(
			handle(),
			HWND_TOPMOST,
			m_WinX,
			m_WinY,
			m_WinW,
			m_WinH,
			SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
		m_WindowShown = true;
		return;
	}

	const bool needsProgressUpdate = m_Snapshot.IsPlaying && (m_HoverAlpha > 0.05f) && (m_Snapshot.DurationMs > 0);
	if (needsRender || m_RenderDirty || needsProgressUpdate)
	{
		m_RenderDirty = false;
		RenderFrame();
	}
}

D2D1_RECT_F MusicWidgetWindow::GetPillRect() const noexcept
{
	const float pillHeight = std::min(40.0f * m_DpiScale, static_cast<float>(m_WinH) - 4.0f * m_DpiScale);
	const float top = (static_cast<float>(m_WinH) - pillHeight) * 0.5f;
	return D2D1::RectF(1.0f, top, static_cast<float>(m_WinW) - 1.0f, top + pillHeight);
}

D2D1_RECT_F MusicWidgetWindow::GetButtonRect(ButtonId id) const noexcept
{
	const D2D1_RECT_F pill = GetPillRect();
	const float btnSize = 26.0f * m_DpiScale;
	const float gap = 2.0f * m_DpiScale;
	const float rightPad = 6.0f * m_DpiScale;
	const float cy = (pill.top + pill.bottom) * 0.5f;
	const float top = cy - btnSize * 0.5f;

	float right = pill.right - rightPad;
	if (id == ButtonId::Next)
	{
		return D2D1::RectF(right - btnSize, top, right, top + btnSize);
	}
	right -= (btnSize + gap);
	if (id == ButtonId::PlayPause)
	{
		return D2D1::RectF(right - btnSize, top, right, top + btnSize);
	}
	right -= (btnSize + gap);
	if (id == ButtonId::Previous)
	{
		return D2D1::RectF(right - btnSize, top, right, top + btnSize);
	}
	return D2D1::RectF(0, 0, 0, 0);
}

MusicWidgetWindow::ButtonId MusicWidgetWindow::HitTestButton(int xPx, int yPx) const noexcept
{
	if (m_HoverAlpha < 0.25f)
	{
		return ButtonId::None;
	}
	const float fx = static_cast<float>(xPx);
	const float fy = static_cast<float>(yPx);
	for (const ButtonId id : { ButtonId::Previous, ButtonId::PlayPause, ButtonId::Next })
	{
		const D2D1_RECT_F r = GetButtonRect(id);
		if (fx >= r.left && fx <= r.right && fy >= r.top && fy <= r.bottom)
		{
			return id;
		}
	}
	return ButtonId::None;
}

void MusicWidgetWindow::DrawTextWithShadow(
	IDWriteTextLayout *layout,
	float x,
	float y,
	float alpha,
	const D2D1_COLOR_F &color)
{
	if (!layout || !m_RenderTarget || alpha <= 0.005f)
	{
		return;
	}

	const float s = m_DpiScale;
	if (auto *outer = UseSolidBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.24f * alpha)))
	{
		m_RenderTarget->DrawTextLayout(D2D1::Point2F(x, y + 1.8f * s), layout, outer);
		m_RenderTarget->DrawTextLayout(D2D1::Point2F(x + 1.0f * s, y + 1.0f * s), layout, outer);
	}
	if (auto *shadow = UseSolidBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.52f * alpha)))
	{
		m_RenderTarget->DrawTextLayout(D2D1::Point2F(x, y + 1.0f * s), layout, shadow);
	}
	if (auto *mainBrush = UseSolidBrush(D2D1::ColorF(color.r, color.g, color.b, color.a * alpha)))
	{
		m_RenderTarget->DrawTextLayout(D2D1::Point2F(x, y), layout, mainBrush);
	}
}

void MusicWidgetWindow::DrawControlIcon(
	ButtonId id,
	const D2D1_RECT_F &rect,
	float alpha,
	bool isHovered,
	bool isPressed,
	bool isPlaying)
{
	if (!m_RenderTarget || !m_D2DFactory || alpha <= 0.01f)
	{
		return;
	}

	const float cx = (rect.left + rect.right) * 0.5f;
	const float cy = (rect.top + rect.bottom) * 0.5f;
	const float radius = (rect.right - rect.left) * 0.46f;

	if (isHovered || isPressed)
	{
		wil::com_ptr<ID2D1SolidColorBrush> bgBrush;
		const float bgAlpha = (isPressed ? 0.26f : 0.16f) * alpha;
		m_RenderTarget->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, bgAlpha), bgBrush.put());
		if (bgBrush)
		{
			m_RenderTarget->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), radius, radius), bgBrush.get());
		}
	}

	wil::com_ptr<ID2D1SolidColorBrush> fgBrush;
	const float fgAlpha = (isPressed ? 0.85f : 0.96f) * alpha;
	m_RenderTarget->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, fgAlpha), fgBrush.put());
	if (!fgBrush)
	{
		return;
	}

	const float s = m_DpiScale;
	if (id == ButtonId::PlayPause)
	{
		if (isPlaying)
		{
			const float barW = 2.6f * s;
			const float barH = 10.5f * s;
			const float gap = 3.0f * s;
			m_RenderTarget->FillRoundedRectangle(
				D2D1::RoundedRect(D2D1::RectF(cx - gap * 0.5f - barW, cy - barH * 0.5f, cx - gap * 0.5f, cy + barH * 0.5f), 1.0f * s, 1.0f * s),
				fgBrush.get());
			m_RenderTarget->FillRoundedRectangle(
				D2D1::RoundedRect(D2D1::RectF(cx + gap * 0.5f, cy - barH * 0.5f, cx + gap * 0.5f + barW, cy + barH * 0.5f), 1.0f * s, 1.0f * s),
				fgBrush.get());
		}
		else
		{
			wil::com_ptr<ID2D1PathGeometry> tri;
			if (SUCCEEDED(m_D2DFactory->CreatePathGeometry(tri.put())))
			{
				wil::com_ptr<ID2D1GeometrySink> sink;
				if (SUCCEEDED(tri->Open(sink.put())))
				{
					sink->BeginFigure(D2D1::Point2F(cx - 3.6f * s, cy - 5.4f * s), D2D1_FIGURE_BEGIN_FILLED);
					sink->AddLine(D2D1::Point2F(cx + 5.2f * s, cy));
					sink->AddLine(D2D1::Point2F(cx - 3.6f * s, cy + 5.4f * s));
					sink->EndFigure(D2D1_FIGURE_END_CLOSED);
					sink->Close();
					m_RenderTarget->FillGeometry(tri.get(), fgBrush.get());
				}
			}
		}
	}
	else if (id == ButtonId::Previous)
	{
		// Bar on left + left-pointing triangle
		m_RenderTarget->FillRoundedRectangle(
			D2D1::RoundedRect(D2D1::RectF(cx - 4.8f * s, cy - 4.8f * s, cx - 3.2f * s, cy + 4.8f * s), 0.7f * s, 0.7f * s),
			fgBrush.get());
		wil::com_ptr<ID2D1PathGeometry> tri;
		if (SUCCEEDED(m_D2DFactory->CreatePathGeometry(tri.put())))
		{
			wil::com_ptr<ID2D1GeometrySink> sink;
			if (SUCCEEDED(tri->Open(sink.put())))
			{
				sink->BeginFigure(D2D1::Point2F(cx + 4.8f * s, cy - 4.6f * s), D2D1_FIGURE_BEGIN_FILLED);
				sink->AddLine(D2D1::Point2F(cx - 2.4f * s, cy));
				sink->AddLine(D2D1::Point2F(cx + 4.8f * s, cy + 4.6f * s));
				sink->EndFigure(D2D1_FIGURE_END_CLOSED);
				sink->Close();
				m_RenderTarget->FillGeometry(tri.get(), fgBrush.get());
			}
		}
	}
	else if (id == ButtonId::Next)
	{
		// Right-pointing triangle + bar on right
		wil::com_ptr<ID2D1PathGeometry> tri;
		if (SUCCEEDED(m_D2DFactory->CreatePathGeometry(tri.put())))
		{
			wil::com_ptr<ID2D1GeometrySink> sink;
			if (SUCCEEDED(tri->Open(sink.put())))
			{
				sink->BeginFigure(D2D1::Point2F(cx - 4.8f * s, cy - 4.6f * s), D2D1_FIGURE_BEGIN_FILLED);
				sink->AddLine(D2D1::Point2F(cx + 2.4f * s, cy));
				sink->AddLine(D2D1::Point2F(cx - 4.8f * s, cy + 4.6f * s));
				sink->EndFigure(D2D1_FIGURE_END_CLOSED);
				sink->Close();
				m_RenderTarget->FillGeometry(tri.get(), fgBrush.get());
			}
		}
		m_RenderTarget->FillRoundedRectangle(
			D2D1::RoundedRect(D2D1::RectF(cx + 3.2f * s, cy - 4.8f * s, cx + 4.8f * s, cy + 4.8f * s), 0.7f * s, 0.7f * s),
			fgBrush.get());
	}
}

void MusicWidgetWindow::RenderFrame()
{
	if (!m_RenderTarget || !m_D2DFactory || !m_DWriteFactory || m_WinW <= 0 || m_WinH <= 0)
	{
		return;
	}

	EnsureBackBuffer(m_WinW, m_WinH);
	if (!m_MemDC || !m_DibBitmap)
	{
		return;
	}

	if (m_DecodedCoverVersion != m_Snapshot.CoverVersion)
	{
		DecodeCoverBitmap(m_Snapshot.CoverBytes);
		m_DecodedCoverVersion = m_Snapshot.CoverVersion;
	}

	const RECT bindRect { 0, 0, m_WinW, m_WinH };
	if (FAILED(m_RenderTarget->BindDC(m_MemDC.get(), &bindRect)))
	{
		return;
	}

	const float visA = EaseOutCubic(m_VisibleAlpha);
	const float hovA = EaseOutCubic(m_HoverAlpha);
	const float s = m_DpiScale;
	const D2D1_RECT_F pill = GetPillRect();
	const float pillRadius = 10.0f * s;

	m_RenderTarget->BeginDraw();
	m_RenderTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

	if (visA > 0.005f)
	{
		// 1. Hit-testable pill area (1/255 alpha when not hovered, frosted translucent glass when hovered)
		{
			wil::com_ptr<ID2D1SolidColorBrush> pillBase;
			const float baseAlpha = std::max(1.0f / 255.0f, 0.40f * hovA) * visA;
			m_RenderTarget->CreateSolidColorBrush(D2D1::ColorF(0.07f, 0.09f, 0.12f, baseAlpha), pillBase.put());
			if (pillBase)
			{
				m_RenderTarget->FillRoundedRectangle(D2D1::RoundedRect(pill, pillRadius, pillRadius), pillBase.get());
			}

			if (hovA > 0.01f)
			{
				// Subtle top-down glass sheen
				D2D1_GRADIENT_STOP stops[2] {
					{ 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f * hovA * visA) },
					{ 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.03f * hovA * visA) }
				};
				wil::com_ptr<ID2D1GradientStopCollection> stopCol;
				wil::com_ptr<ID2D1LinearGradientBrush> sheenBrush;
				if (SUCCEEDED(m_RenderTarget->CreateGradientStopCollection(stops, 2, stopCol.put())) &&
					SUCCEEDED(m_RenderTarget->CreateLinearGradientBrush(
						D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, pill.top), D2D1::Point2F(0, pill.bottom)),
						stopCol.get(),
						sheenBrush.put())))
				{
					m_RenderTarget->FillRoundedRectangle(D2D1::RoundedRect(pill, pillRadius, pillRadius), sheenBrush.get());
				}

				// Soft luminous glass border
				wil::com_ptr<ID2D1SolidColorBrush> borderBrush;
				m_RenderTarget->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f * hovA * visA), borderBrush.put());
				if (borderBrush)
				{
					const D2D1_RECT_F borderRect = D2D1::RectF(pill.left + 0.5f, pill.top + 0.5f, pill.right - 0.5f, pill.bottom - 0.5f);
					m_RenderTarget->DrawRoundedRectangle(D2D1::RoundedRect(borderRect, pillRadius, pillRadius), borderBrush.get(), 1.0f);
				}
			}
		}

		// 2. Rounded album art cover (32x32dp)
		const float coverSize = 32.0f * s;
		const float coverLeft = pill.left + 6.0f * s;
		const float coverTop = (pill.top + pill.bottom - coverSize) * 0.5f;
		const D2D1_RECT_F coverRect = D2D1::RectF(coverLeft, coverTop, coverLeft + coverSize, coverTop + coverSize);
		const float coverRadius = 6.5f * s;

		// Soft shadow behind cover
		{
			wil::com_ptr<ID2D1SolidColorBrush> coverShadow;
			m_RenderTarget->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.34f * visA), coverShadow.put());
			if (coverShadow)
			{
				const D2D1_RECT_F shadowRect = D2D1::RectF(coverRect.left, coverRect.top + 1.5f * s, coverRect.right, coverRect.bottom + 1.5f * s);
				m_RenderTarget->FillRoundedRectangle(D2D1::RoundedRect(shadowRect, coverRadius, coverRadius), coverShadow.get());
			}
		}

		if (m_CoverBitmap)
		{
			wil::com_ptr<ID2D1RoundedRectangleGeometry> clipGeo;
			if (SUCCEEDED(m_D2DFactory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(coverRect, coverRadius, coverRadius), clipGeo.put())))
			{
				wil::com_ptr<ID2D1Layer> layer;
				if (SUCCEEDED(m_RenderTarget->CreateLayer(layer.put())))
				{
					m_RenderTarget->PushLayer(
						D2D1::LayerParameters(coverRect, clipGeo.get(), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), visA),
						layer.get());

					const D2D1_SIZE_F bmpSize = m_CoverBitmap->GetSize();
					// Center-crop square cover
					D2D1_RECT_F srcRect = D2D1::RectF(0, 0, bmpSize.width, bmpSize.height);
					if (bmpSize.width > bmpSize.height)
					{
						const float diff = (bmpSize.width - bmpSize.height) * 0.5f;
						srcRect.left = diff;
						srcRect.right = bmpSize.width - diff;
					}
					else if (bmpSize.height > bmpSize.width)
					{
						const float diff = (bmpSize.height - bmpSize.width) * 0.5f;
						srcRect.top = diff;
						srcRect.bottom = bmpSize.height - diff;
					}

					m_RenderTarget->DrawBitmap(m_CoverBitmap.get(), coverRect, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, srcRect);
					m_RenderTarget->PopLayer();
				}
			}
		}
		else
		{
			// Fallback sleek music note tile
			wil::com_ptr<ID2D1SolidColorBrush> tileBg;
			wil::com_ptr<ID2D1SolidColorBrush> noteFg;
			m_RenderTarget->CreateSolidColorBrush(D2D1::ColorF(0.12f, 0.14f, 0.18f, 0.65f * visA), tileBg.put());
			m_RenderTarget->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.90f * visA), noteFg.put());
			if (tileBg)
			{
				m_RenderTarget->FillRoundedRectangle(D2D1::RoundedRect(coverRect, coverRadius, coverRadius), tileBg.get());
			}
			if (noteFg && m_PrimaryFont)
			{
				const std::wstring glyph = L"\u266B";
				wil::com_ptr<IDWriteTextLayout> noteLayout;
				if (SUCCEEDED(m_DWriteFactory->CreateTextLayout(glyph.c_str(), static_cast<UINT32>(glyph.size()), m_PrimaryFont.get(), coverSize, coverSize, noteLayout.put())))
				{
					noteLayout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
					m_RenderTarget->DrawTextLayout(D2D1::Point2F(coverRect.left, coverRect.top), noteLayout.get(), noteFg.get());
				}
			}
		}

		// Subtle crisp rim around album art
		{
			wil::com_ptr<ID2D1SolidColorBrush> rimBrush;
			m_RenderTarget->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f * visA), rimBrush.put());
			if (rimBrush)
			{
				m_RenderTarget->DrawRoundedRectangle(D2D1::RoundedRect(coverRect, coverRadius, coverRadius), rimBrush.get(), 1.0f);
			}
		}

		// 3. Primary line (synced lyric or title) + Secondary line (title · artist or artist)
		const float textLeft = coverRect.right + 10.0f * s;
		const float controlsReserve = (86.0f * s) * hovA;
		const float textRight = pill.right - 10.0f * s - controlsReserve;
		const float textWidth = std::max(24.0f, textRight - textLeft);

		const float primaryTop = pill.top + 3.0f * s;
		const float primaryHeight = 19.0f * s;
		const float secondaryTop = pill.top + 21.0f * s;
		const float secondaryHeight = 15.0f * s;

		// Build secondary line text
		const bool showingLyrics = m_Config.ShowLyrics && m_Snapshot.Lyrics.HasSynced && !m_CurrentPrimaryText.empty() && (m_CurrentPrimaryText != m_Snapshot.Title);
		std::wstring secondaryText;
		if (showingLyrics)
		{
			if (!m_Snapshot.Title.empty() && !m_Snapshot.Artist.empty())
			{
				secondaryText = m_Snapshot.Title + L" · " + m_Snapshot.Artist;
			}
			else if (!m_Snapshot.Title.empty())
			{
				secondaryText = m_Snapshot.Title;
			}
			else
			{
				secondaryText = m_Snapshot.Artist;
			}
		}
		else
		{
			if (m_Snapshot.Artist.empty())
			{
				if (m_IsChineseLocale)
				{
					secondaryText = m_Snapshot.IsPlaying ? L"正在播放" : L"已暂停";
				}
				else
				{
					secondaryText = m_Snapshot.IsPlaying ? L"Now Playing" : L"Paused";
				}
			}
			else
			{
				secondaryText = m_Snapshot.Artist;
			}
		}

		// Draw clipped primary line with smooth vertical slide + marquee
		if (m_PrimaryFont)
		{
			const D2D1_RECT_F clipRect = D2D1::RectF(textLeft, pill.top + 1.0f * s, textLeft + textWidth, primaryTop + primaryHeight + 2.0f * s);
			m_RenderTarget->PushAxisAlignedClip(clipRect, D2D1_ANTIALIAS_MODE_ALIASED);

			const float transEased = EaseOutCubic(m_LyricTransition);
			if (m_LyricTransition < 0.99f && !m_PreviousPrimaryText.empty())
			{
				wil::com_ptr<IDWriteTextLayout> prevLayout;
				if (SUCCEEDED(m_DWriteFactory->CreateTextLayout(
						m_PreviousPrimaryText.c_str(),
						static_cast<UINT32>(m_PreviousPrimaryText.size()),
						m_PrimaryFont.get(),
						4096.0f,
						primaryHeight,
						prevLayout.put())))
				{
					const float outOffsetY = -8.0f * s * transEased;
					DrawTextWithShadow(prevLayout.get(), textLeft - m_PreviousMarqueeOffset, primaryTop + outOffsetY, visA * (1.0f - transEased), D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
				}
			}

			if (!m_CurrentPrimaryText.empty())
			{
				wil::com_ptr<IDWriteTextLayout> curLayout;
				if (SUCCEEDED(m_DWriteFactory->CreateTextLayout(
						m_CurrentPrimaryText.c_str(),
						static_cast<UINT32>(m_CurrentPrimaryText.size()),
						m_PrimaryFont.get(),
						4096.0f,
						primaryHeight,
						curLayout.put())))
				{
					const float inOffsetY = (m_LyricTransition < 0.99f) ? (8.0f * s * (1.0f - transEased)) : 0.0f;
					DrawTextWithShadow(curLayout.get(), textLeft - m_MarqueeOffset, primaryTop + inOffsetY, visA * transEased, D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
				}
			}

			m_RenderTarget->PopAxisAlignedClip();
		}

		// Draw secondary line
		if (m_SecondaryFont && !secondaryText.empty())
		{
			wil::com_ptr<IDWriteTextLayout> secLayout;
			if (SUCCEEDED(m_DWriteFactory->CreateTextLayout(
					secondaryText.c_str(),
					static_cast<UINT32>(secondaryText.size()),
					m_SecondaryFont.get(),
					textWidth,
					secondaryHeight,
					secLayout.put())))
			{
				DrawTextWithShadow(secLayout.get(), textLeft, secondaryTop, visA, D2D1::ColorF(0.95f, 0.96f, 0.98f, 0.80f));
			}
		}

		// 4. Hover-revealed media controls (Previous / Play-Pause / Next)
		if (hovA > 0.02f)
		{
			const float ctrlAlpha = hovA * visA;
			DrawControlIcon(ButtonId::Previous, GetButtonRect(ButtonId::Previous), ctrlAlpha, m_HoveredButton == ButtonId::Previous, m_PressedButton == ButtonId::Previous, m_Snapshot.IsPlaying);
			DrawControlIcon(ButtonId::PlayPause, GetButtonRect(ButtonId::PlayPause), ctrlAlpha, m_HoveredButton == ButtonId::PlayPause, m_PressedButton == ButtonId::PlayPause, m_Snapshot.IsPlaying);
			DrawControlIcon(ButtonId::Next, GetButtonRect(ButtonId::Next), ctrlAlpha, m_HoveredButton == ButtonId::Next, m_PressedButton == ButtonId::Next, m_Snapshot.IsPlaying);
		}

		// 5. Ultra-thin progress bar at bottom edge on hover
		if (hovA > 0.05f && m_Snapshot.DurationMs > 0)
		{
			const float progress = std::clamp(static_cast<float>(m_Snapshot.PositionMs) / static_cast<float>(m_Snapshot.DurationMs), 0.0f, 1.0f);
			const float barPad = 10.0f * s;
			const float barH = 2.0f * s;
			const float barTop = pill.bottom - barH - 1.0f * s;
			const float barLeft = pill.left + barPad;
			const float barFullW = std::max(10.0f, (pill.right - barPad) - barLeft);

			wil::com_ptr<ID2D1SolidColorBrush> trackBrush;
			wil::com_ptr<ID2D1SolidColorBrush> fillBrush;
			m_RenderTarget->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f * hovA * visA), trackBrush.put());
			m_RenderTarget->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.72f * hovA * visA), fillBrush.put());

			if (trackBrush)
			{
				m_RenderTarget->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(barLeft, barTop, barLeft + barFullW, barTop + barH), 1.0f * s, 1.0f * s), trackBrush.get());
			}
			if (fillBrush && progress > 0.001f)
			{
				m_RenderTarget->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(barLeft, barTop, barLeft + barFullW * progress, barTop + barH), 1.0f * s, 1.0f * s), fillBrush.get());
			}
		}
	}

	const HRESULT endHr = m_RenderTarget->EndDraw();
	if (endHr == D2DERR_RECREATE_TARGET)
	{
		RecreateRenderTarget();
		m_RenderDirty = true;
		return;
	}

	POINT ptSrc { 0, 0 };
	POINT ptDst { m_WinX, m_WinY };
	SIZE sz { m_WinW, m_WinH };
	BLENDFUNCTION blend { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
	UpdateLayeredWindow(handle(), nullptr, &ptDst, &sz, m_MemDC.get(), &ptSrc, 0, &blend, ULW_ALPHA);
}

void MusicWidgetWindow::ShowContextMenu(POINT screenPt)
{
	wil::unique_hmenu menu(CreatePopupMenu());
	if (!menu)
	{
		return;
	}

	if (m_IsChineseLocale)
	{
		AppendMenuW(menu.get(), MF_STRING, CMD_PLAY_PAUSE, m_Snapshot.IsPlaying ? L"暂停" : L"播放");
		AppendMenuW(menu.get(), MF_STRING, CMD_PREV_TRACK, L"上一首");
		AppendMenuW(menu.get(), MF_STRING, CMD_NEXT_TRACK, L"下一首");
		AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
		AppendMenuW(menu.get(), MF_STRING | (m_Config.ShowLyrics ? MF_CHECKED : 0), CMD_TOGGLE_LYRICS, L"显示实时歌词");
		AppendMenuW(menu.get(), MF_STRING, CMD_LYRICS_EARLIER, L"歌词提前 0.5 秒");
		AppendMenuW(menu.get(), MF_STRING, CMD_LYRICS_LATER, L"歌词延后 0.5 秒");
		if (m_Config.LyricsOffsetMs != 0)
		{
			AppendMenuW(menu.get(), MF_STRING, CMD_LYRICS_RESET_OFFSET, L"重置歌词时间偏移");
		}
		AppendMenuW(menu.get(), MF_STRING, CMD_OPEN_SETTINGS, L"编辑 TranslucentTB 配置 (settings.json)");
		AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
		AppendMenuW(menu.get(), MF_STRING, CMD_HIDE_WIDGET, L"隐藏音乐组件");
	}
	else
	{
		AppendMenuW(menu.get(), MF_STRING, CMD_PLAY_PAUSE, m_Snapshot.IsPlaying ? L"Pause" : L"Play");
		AppendMenuW(menu.get(), MF_STRING, CMD_PREV_TRACK, L"Previous Track");
		AppendMenuW(menu.get(), MF_STRING, CMD_NEXT_TRACK, L"Next Track");
		AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
		AppendMenuW(menu.get(), MF_STRING | (m_Config.ShowLyrics ? MF_CHECKED : 0), CMD_TOGGLE_LYRICS, L"Show Synced Lyrics");
		AppendMenuW(menu.get(), MF_STRING, CMD_LYRICS_EARLIER, L"Lyrics Earlier (+0.5s)");
		AppendMenuW(menu.get(), MF_STRING, CMD_LYRICS_LATER, L"Lyrics Later (-0.5s)");
		if (m_Config.LyricsOffsetMs != 0)
		{
			AppendMenuW(menu.get(), MF_STRING, CMD_LYRICS_RESET_OFFSET, L"Reset Lyrics Offset");
		}
		AppendMenuW(menu.get(), MF_STRING, CMD_OPEN_SETTINGS, L"Edit Settings (settings.json)");
		AppendMenuW(menu.get(), MF_SEPARATOR, 0, nullptr);
		AppendMenuW(menu.get(), MF_STRING, CMD_HIDE_WIDGET, L"Hide Music Widget");
	}

	SetForegroundWindow(handle());
	const UINT cmd = TrackPopupMenuEx(menu.get(), TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, screenPt.x, screenPt.y, handle(), nullptr);
	PostMessageW(handle(), WM_NULL, 0, 0);

	switch (cmd)
	{
	case CMD_PLAY_PAUSE:
		if (m_Media) m_Media->TogglePlayPause();
		break;
	case CMD_PREV_TRACK:
		if (m_Media) m_Media->PreviousTrack();
		break;
	case CMD_NEXT_TRACK:
		if (m_Media) m_Media->NextTrack();
		break;
	case CMD_TOGGLE_LYRICS:
		m_Config.ShowLyrics = !m_Config.ShowLyrics;
		m_ConfigManager.GetConfig().MusicWidget.ShowLyrics = m_Config.ShowLyrics;
		m_ConfigManager.SaveConfig();
		TickAnimation();
		break;
	case CMD_LYRICS_EARLIER:
		m_Config.LyricsOffsetMs = std::clamp(m_Config.LyricsOffsetMs + 500, -30000, 30000);
		m_ConfigManager.GetConfig().MusicWidget.LyricsOffsetMs = m_Config.LyricsOffsetMs;
		m_ConfigManager.SaveConfig();
		TickAnimation();
		break;
	case CMD_LYRICS_LATER:
		m_Config.LyricsOffsetMs = std::clamp(m_Config.LyricsOffsetMs - 500, -30000, 30000);
		m_ConfigManager.GetConfig().MusicWidget.LyricsOffsetMs = m_Config.LyricsOffsetMs;
		m_ConfigManager.SaveConfig();
		TickAnimation();
		break;
	case CMD_LYRICS_RESET_OFFSET:
		m_Config.LyricsOffsetMs = 0;
		m_ConfigManager.GetConfig().MusicWidget.LyricsOffsetMs = 0;
		m_ConfigManager.SaveConfig();
		TickAnimation();
		break;
	case CMD_OPEN_SETTINGS:
		m_ConfigManager.EditConfigFile();
		break;
	case CMD_HIDE_WIDGET:
		m_Config.Enabled = false;
		m_ConfigManager.GetConfig().MusicWidget.Enabled = false;
		m_ConfigManager.SaveConfig();
		TickAnimation();
		break;
	default:
		break;
	}
}

LRESULT MusicWidgetWindow::MessageHandler(UINT uMsg, WPARAM wParam, LPARAM lParam)
{
	if (m_TaskbarCreatedMsg != 0 && uMsg == m_TaskbarCreatedMsg)
	{
		UpdateAnchorAndZOrder(true);
		return 0;
	}

	switch (uMsg)
	{
	case WM_APP_MEDIA_UPDATED:
		try
		{
			if (m_Media)
			{
				m_Snapshot = m_Media->GetSnapshot();
				m_RenderDirty = true;
				if (m_RenderedTrackVersion != m_Snapshot.TrackVersion)
				{
					m_RenderedTrackVersion = m_Snapshot.TrackVersion;
					m_LastLyricIndex = static_cast<size_t>(-1);
					m_MarqueeOffset = 0.0f;
					m_MarqueePauseTimer = 0.8f;
					m_MarqueeWaitingEnd = false;
				}
			}
			TickAnimation();
		}
		catch (...)
		{
		}
		return 0;

	case WM_TIMER:
		if (wParam == TIMER_TICK_ID || wParam == TIMER_SLOW_ID)
		{
			try
			{
				TickAnimation();
			}
			catch (...)
			{
			}
		}
		return 0;

	case WM_MOUSEMOVE:
	{
		if (!m_TrackingMouse)
		{
			TRACKMOUSEEVENT tme { sizeof(TRACKMOUSEEVENT), TME_LEAVE, handle(), 0 };
			TrackMouseEvent(&tme);
			m_TrackingMouse = true;
		}
		const bool wasHovered = m_IsHovered;
		m_IsHovered = true;
		const ButtonId hit = HitTestButton(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
		if (hit != m_HoveredButton || !wasHovered)
		{
			m_HoveredButton = hit;
			TickAnimation();
			if (m_WindowShown)
			{
				RenderFrame();
			}
		}
		return 0;
	}

	case WM_MOUSELEAVE:
		m_TrackingMouse = false;
		m_IsHovered = false;
		m_HoveredButton = ButtonId::None;
		m_PressedButton = ButtonId::None;
		TickAnimation();
		return 0;

	case WM_LBUTTONDOWN:
	{
		const ButtonId hit = HitTestButton(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
		if (hit != ButtonId::None)
		{
			m_PressedButton = hit;
			SetCapture(handle());
			RenderFrame();
		}
		return 0;
	}

	case WM_LBUTTONUP:
	{
		if (GetCapture() == handle())
		{
			ReleaseCapture();
		}
		const ButtonId hit = HitTestButton(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
		const ButtonId pressed = m_PressedButton;
		m_PressedButton = ButtonId::None;

		if (pressed != ButtonId::None && pressed == hit && m_Media)
		{
			switch (pressed)
			{
			case ButtonId::Previous:
				m_Media->PreviousTrack();
				break;
			case ButtonId::PlayPause:
				m_Media->TogglePlayPause();
				break;
			case ButtonId::Next:
				m_Media->NextTrack();
				break;
			default:
				break;
			}
		}
		else if (pressed == ButtonId::None && m_Media)
		{
			// Clicking on album art / text area toggles play/pause conveniently
			m_Media->TogglePlayPause();
		}

		if (m_WindowShown)
		{
			RenderFrame();
		}
		return 0;
	}

	case WM_RBUTTONUP:
	{
		POINT pt { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
		ClientToScreen(handle(), &pt);
		ShowContextMenu(pt);
		return 0;
	}

	case WM_SETCURSOR:
		if (LOWORD(lParam) == HTCLIENT)
		{
			SetCursor(LoadCursorW(nullptr, m_HoveredButton != ButtonId::None ? IDC_HAND : IDC_ARROW));
			return TRUE;
		}
		break;

	case WM_MOUSEACTIVATE:
		return MA_NOACTIVATE;

	case WM_DISPLAYCHANGE:
	case WM_DPICHANGED:
		UpdateAnchorAndZOrder(true);
		if (m_WindowShown)
		{
			RenderFrame();
		}
		return 0;

	default:
		break;
	}

	return MessageWindow::MessageHandler(uMsg, wParam, lParam);
}
