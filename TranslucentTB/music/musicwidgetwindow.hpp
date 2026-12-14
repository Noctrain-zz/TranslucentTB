#pragma once
#include "arch.h"
#include <chrono>
#include <cstdint>
#include <d2d1.h>
#include <dwrite.h>
#include <functional>
#include <memory>
#include <string>
#include <wincodec.h>
#include <wil/com.h>
#include <wil/resource.h>
#include <windef.h>

#include "config/musicwidgetconfig.hpp"
#include "mediacontroller.hpp"
#include "../windows/messagewindow.hpp"

class ConfigManager;

class MusicWidgetWindow final : public MessageWindow {
public:
	MusicWidgetWindow(HINSTANCE hInstance, ConfigManager &configManager);
	~MusicWidgetWindow();

	MusicWidgetWindow(const MusicWidgetWindow &) = delete;
	MusicWidgetWindow &operator=(const MusicWidgetWindow &) = delete;

	void ConfigurationChanged();
	void Shutdown();

private:
	enum class ButtonId {
		None = 0,
		Previous,
		PlayPause,
		Next
	};

	static constexpr UINT WM_APP_MEDIA_UPDATED = WM_APP + 41;
	static constexpr UINT_PTR TIMER_TICK_ID = 101;
	static constexpr UINT_PTR TIMER_SLOW_ID = 102;

	LRESULT MessageHandler(UINT uMsg, WPARAM wParam, LPARAM lParam) override;

	void InitGraphics();
	void RecreateRenderTarget();
	ID2D1SolidColorBrush *UseSolidBrush(const D2D1_COLOR_F &color) noexcept;
	void EnsureBackBuffer(int widthPx, int heightPx);
	void DecodeCoverBitmap(const std::vector<uint8_t> &bytes);
	void RebuildTextFormats(float dpiScale);

	void UpdateAnchorAndZOrder(bool forceMove = false);
	bool IsFullscreenActive() const;
	bool ShouldBeVisible(std::chrono::steady_clock::time_point now) const;
	void TickAnimation();
	void RenderFrame();

	D2D1_RECT_F GetPillRect() const noexcept;
	D2D1_RECT_F GetButtonRect(ButtonId id) const noexcept;
	ButtonId HitTestButton(int xPx, int yPx) const noexcept;
	void ShowContextMenu(POINT screenPt);

	void DrawTextWithShadow(
		IDWriteTextLayout *layout,
		float x,
		float y,
		float alpha,
		const D2D1_COLOR_F &color);

	void DrawControlIcon(
		ButtonId id,
		const D2D1_RECT_F &rect,
		float alpha,
		bool isHovered,
		bool isPressed,
		bool isPlaying);

	ConfigManager &m_ConfigManager;
	MusicWidgetConfig m_Config;
	std::unique_ptr<MediaController> m_Media;

	UINT m_TaskbarCreatedMsg = 0;

	// Graphics resources
	wil::com_ptr<ID2D1Factory> m_D2DFactory;
	wil::com_ptr<IDWriteFactory> m_DWriteFactory;
	wil::com_ptr<IWICImagingFactory> m_WicFactory;
	wil::com_ptr<ID2D1DCRenderTarget> m_RenderTarget;
	wil::com_ptr<ID2D1SolidColorBrush> m_SolidBrush;
	wil::com_ptr<IDWriteTextFormat> m_PrimaryFont;
	wil::com_ptr<IDWriteTextFormat> m_SecondaryFont;
	wil::com_ptr<ID2D1Bitmap> m_CoverBitmap;

	wil::unique_hdc m_MemDC;
	wil::unique_hbitmap m_DibBitmap;
	HBITMAP m_OldBitmap = nullptr;
	int m_BufWidth = 0;
	int m_BufHeight = 0;
	float m_DpiScale = 1.0f;

	// Window geometry (physical px)
	int m_WinX = 0;
	int m_WinY = 0;
	int m_WinW = 380;
	int m_WinH = 48;
	bool m_WindowShown = false;
	bool m_IsShuttingDown = false;

	// Cached media snapshot
	MediaSnapshot m_Snapshot;
	uint64_t m_DecodedCoverVersion = 0;
	uint64_t m_RenderedTrackVersion = 0;

	// Lyric transition & marquee animation state
	std::wstring m_CurrentPrimaryText;
	std::wstring m_PreviousPrimaryText;
	size_t m_LastLyricIndex = static_cast<size_t>(-1);
	int64_t m_CurrentLyricStartMs = 0;
	int64_t m_CurrentLyricEndMs = 0;
	bool m_ShowingSyncedLyric = false;
	float m_LyricTransition = 1.0f; // 0 -> 1
	float m_MarqueeOffset = 0.0f;
	float m_PreviousMarqueeOffset = 0.0f;
	float m_MarqueePauseTimer = 0.8f;
	bool m_MarqueeWaitingEnd = false;

	// Hover / visibility animation state
	bool m_IsHovered = false;
	bool m_TrackingMouse = false;
	ButtonId m_HoveredButton = ButtonId::None;
	ButtonId m_PressedButton = ButtonId::None;

	float m_HoverAlpha = 0.0f;
	float m_VisibleAlpha = 0.0f;
	bool m_FullscreenCached = false;
	std::chrono::steady_clock::time_point m_LastTick {};
	std::chrono::steady_clock::time_point m_LastSlowCheck {};
	std::chrono::steady_clock::time_point m_LastFallbackPoll {};
	bool m_HighFreqTimerActive = false;
	UINT m_SlowTimerIntervalMs = 250;
	bool m_IsChineseLocale = false;
	bool m_RenderDirty = true;
};
