#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <wrl/client.h>
#include <string>

#include "core/MailService.h"
#include "modules/dock/SpringAnimator.h"
#include "modules/island/ClipboardStore.h"
#include "modules/island/HydrationStore.h"
#include "modules/island/NotesStore.h"

namespace lg {

class AppContext;

class IslandWindow {
public:
    IslandWindow() = default;
    ~IslandWindow();

    IslandWindow(const IslandWindow&) = delete;
    IslandWindow& operator=(const IslandWindow&) = delete;

    bool Create(AppContext& ctx);
    void Destroy();

    bool StepAndRender(float dt);
    void SetFullscreenHidden(bool hidden);
    void EnsureTopmostOverDesktop();
    void RefreshTheme(bool isLightTheme);
    void RefreshDisplayGeometry();
    void SetPetEnabled(bool enabled);
    void OnDeviceLost();
    void OnDeviceRestored();

    bool IsCreated() const { return m_overlayHwnd != nullptr; }

private:
    enum class Tab {
        Overview = 0,
        Music = 1,
        Clipboard = 2,
        Notes = 3,
        AiQuota = 4,
        Mail = 5
    };

    static constexpr UINT_PTR kTimerAutoCollapse = 2001;
    static constexpr UINT_PTR kTimerMinuteClock = 2002;
    static constexpr UINT_PTR kTimerToastClear = 2003;
    static constexpr UINT_PTR kTimerHoverExpand = 2004;
    static constexpr UINT_PTR kTimerPetBlink = 2005;
    static constexpr UINT_PTR kTimerNextLyric = 2006;
    static constexpr UINT_PTR kTimerPlaybackTick = 2007;
    static constexpr UINT_PTR kTimerMailAlert = 2008;
    static constexpr UINT_PTR kTimerTabDwell = 2009;
    static constexpr UINT_PTR kTimerSysPerf = 2010;
    static constexpr UINT_PTR kTimerFocusTick = 2011;

    static constexpr float kMaxOverlayW = 608.0f;
    static constexpr float kMaxOverlayH = 348.0f;
    static constexpr float kExpandedW = 556.0f;
    static constexpr float kExpandedH = 304.0f;
    static constexpr float kTopMarginDip = 0.0f;

    static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK BackdropWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleOverlayMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool CreateRenderResources();
    void ReleaseRenderResources();
    bool BindBackBuffer();
    bool CreateTextFormats();
    void ApplyBackdropAcrylic(bool isLightTheme);
    void UpdateBackdropRoundRegion(int widthPx, int heightPx, int radiusPx);
    void SyncWindowBounds();

    void UpdateTargetSize();
    void SetExpanded(bool expanded);
    void RefreshPowerStatus();
    void RefreshCompactClockText();
    void ScheduleMinuteClockTimer();
    void ShowToast(const std::wstring& msg);
    void RegisterMouseRawInput(bool enable);
    void ScheduleNextPetBlink();
    void UpdatePetGazeFromGlobalCursor();
    void DrawCompanionPet(ID2D1DeviceContext* dc, float cx, float cy, float radius, float alpha);

    D2D1_RECT_F CurrentCapsuleRectDip() const;
    bool IsPointInCurrentCapsule(float dipX, float dipY) const;
    bool IsPointInNotesInput(float dipX, float dipY) const;
    void HandleClick(float dipX, float dipY);

    void DrawGlassCapsule(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float radius);
    void DrawCollapsedContent(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float alpha);
    void DrawExpandedContent(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float alpha);
    void DrawBatteryBadge(ID2D1DeviceContext* dc, float rightX, float centerY, float alpha);
    void DrawOverviewTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& contentRect, float alpha);
    void DrawMusicTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& contentRect, float alpha);
    void DrawClipboardTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& contentRect, float alpha);
    void DrawNotesTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& contentRect, float alpha);
    void DrawStatsAndHydrationTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& contentRect, float alpha);
    void DrawAiQuotaTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& contentRect, float alpha);
    void DrawMailTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& contentRect, float alpha);

    void SyncLyricsAndPlaybackTimers();
    void SyncSysPerfTimer();
    void SampleSystemPerformance();
    void UpdateHydrationTargets(bool snap);
    void HandleMusicSeekDrag(float dipX);
    D2D1_RECT_F MusicSeekBarRect() const;

    AppContext* m_ctx = nullptr;
    HWND m_backdropHwnd = nullptr;
    HWND m_overlayHwnd = nullptr;

    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2dContext;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_targetBitmap;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_dcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_dcompVisual;

    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_smallFormat;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_smallBoldFormat;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_titleFormat;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_centerSmallFormat;

    ClipboardStore m_clipboard;
    NotesStore m_notes;
    HydrationStore m_hydration;

    float m_dpiScale = 1.0f;
    RECT m_workArea{};
    bool m_isLightTheme = false;
    bool m_fullscreenHidden = false;
    bool m_trackingMouse = false;

    bool m_expanded = false;
    bool m_pinned = false;
    bool m_allowElevate = false;
    bool m_dirty = true;
    bool m_hoverExpandArmed = false;
    bool m_petEnabled = true;
    bool m_rawInputRegistered = false;
    bool m_petHovered = false;
    bool m_petBlinking = false;
    float m_petBlinkPhase = 0.0f;
    SpringValue m_petLookX{ 0.0f, 0.0f, 0.0f };
    SpringValue m_petLookY{ 0.0f, 0.0f, 0.0f };
    float m_petCenterDipX = 0.0f;
    float m_petCenterDipY = 0.0f;
    float m_petRadiusDip = 9.0f;
    Tab m_activeTab = Tab::Overview;

    SpringValue m_width{ 98.0f, 98.0f, 0.0f };
    SpringValue m_height{ 13.0f, 13.0f, 0.0f };
    SpringValue m_radius{ 6.5f, 6.5f, 0.0f };
    SpringValue m_topOffsetY{ -3.0f, -3.0f, 0.0f };
    SpringValue m_collapsedContentAlpha{ 0.0f, 0.0f, 0.0f };
    SpringValue m_expandAlpha{ 0.0f, 0.0f, 0.0f };
    SpringValue m_tabPillX{ 0.0f, 0.0f, 0.0f };
    SpringValue m_tabContentAlpha{ 1.0f, 1.0f, 0.0f };
    int m_hoveredTab = -1;
    int m_dwellPendingTab = -1;

    // 电池状态（仅带电池设备显示）
    bool m_hasBattery = false;
    bool m_isCharging = false;
    int m_batteryPercent = 100;
    std::wstring m_compactTimeText;
    std::wstring m_compactDateText;

    // 实时系统性能（仅在展开且位于「总览」页时每秒采样一次，收起即停零占用）
    float m_cpuPercent = 0.0f;
    float m_ramPercent = 0.0f;
    float m_ramUsedGb = 0.0f;
    float m_ramTotalGb = 0.0f;
    ULONGLONG m_prevCpuIdle = 0;
    ULONGLONG m_prevCpuKernel = 0;
    ULONGLONG m_prevCpuUser = 0;

    // 快捷番茄专注钟（差异化特色功能，运行时收起态岛上实时显示倒计时）
    bool m_focusRunning = false;
    bool m_focusBreakMode = false;
    int m_focusRemainSec = 25 * 60;

    // 交互状态
    float m_mouseDipX = -1.0f;
    float m_mouseDipY = -1.0f;
    int m_clipScroll = 0;
    int m_noteScroll = 0;
    int m_aiScroll = 0;
    int m_mailScroll = 0;
    bool m_mailAlertActive = false;
    MailHeaderItem m_mailAlertItem;
    std::wstring m_toastText;
    std::wstring m_noteInput;
    bool m_inputFocused = false;
    bool m_draggingSeek = false;
    std::wstring m_currentLyric;
    SpringValue m_lyricFade{ 1.0f, 1.0f, 0.0f };
    SpringValue m_bucket1Fill{ 0.0f, 0.0f, 0.0f };
    SpringValue m_bucket2Fill{ 0.0f, 0.0f, 0.0f };

    int m_overlayX = 0;
    int m_overlayY = 0;
    int m_overlayW = 0;
    int m_overlayH = 0;
    int m_lastBackdropW = 0;
    int m_lastBackdropH = 0;
    int m_lastBackdropR = 0;
};

} // namespace lg
