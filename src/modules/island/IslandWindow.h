#pragma once

#include <windows.h>
#include <d3d11.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <wrl/client.h>
#include <cstdint>
#include <string>
#include <vector>

#include "core/LiquidGlassLensEffect.h"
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
    void ApplyUiScale();
    void ApplyEdgeFromConfig();
    void PlaceOverlay();

    bool IsCreated() const { return m_renderHwnd != nullptr; }

private:
    enum class IslandState {
        Compact = 0,       // State 1: 常态微胶囊 (164-216 x 32 DIP)
        MusicBar = 1,      // State 2: 音乐实时歌词条 (310-390 x 36 DIP)
        Expanded = 2       // State 3: iOS 展开全能大卡 (468 x 224 DIP, 圆角 30)
    };

    enum class Tab {
        Overview = 0,
        Music = 1,
        Clipboard = 2,
        Notes = 3,
        AiQuota = 4,
        Mail = 5
    };
    static constexpr int kTabCount = 6;

    // 定时器 ID
    static constexpr UINT_PTR kTimerHoverExpand = 2201;
    static constexpr UINT_PTR kTimerHoverOutGrace = 2202;
    static constexpr UINT_PTR kTimerMinuteClock = 2203;
    static constexpr UINT_PTR kTimerPetBlink = 2204;
    static constexpr UINT_PTR kTimerDoubleBlink = 2205;
    static constexpr UINT_PTR kTimerIdleSuspend = 2206;
    static constexpr UINT_PTR kTimerAltPoll = 2207;
    static constexpr UINT_PTR kTimerSysPerf = 2208;
    static constexpr UINT_PTR kTimerFocusTick = 2209;
    static constexpr UINT_PTR kTimerToastClear = 2210;
    static constexpr UINT_PTR kTimerExpandGuard = 2211;
    static constexpr UINT_PTR kTimerClipboardDebounce = 2212;
    static constexpr UINT kMsgClipboardTextReady = WM_APP + 240;

    // 几何与交互尺寸（DIP，对标 iOS 原生灵动岛比例）
    static constexpr float kCanvasBaseW = 520.0f;
    static constexpr float kCanvasBaseH = 268.0f;
    static constexpr float kTopMarginDip = 6.0f;
    static constexpr float kCanvasTopPadDip = 12.0f;

    static constexpr float kCompactH = 32.0f;
    static constexpr float kCompactMinW = 164.0f;
    static constexpr float kCompactMaxW = 216.0f;
    static constexpr float kMusicBarH = 36.0f;
    static constexpr float kMusicBarMinW = 310.0f;
    static constexpr float kMusicBarMaxW = 390.0f;
    static constexpr float kExpandedW = 468.0f;
    static constexpr float kExpandedH = 224.0f;
    static constexpr float kExpandedRadius = 30.0f;

    // 交互延时（毫秒）
    static constexpr UINT kHoverExpandDelayMs = 140;
    static constexpr UINT kHoverOutGraceMs = 320;
    static constexpr UINT kCursorIdleSuspendMs = 1500;

    // 240Hz 固定微步长弹簧参数（iOS 弹性展开 + 优雅长尾临界阻尼收起）
    static constexpr float kSubstepSec = 1.0f / 240.0f;
    static constexpr float kExpandStiffness = 280.0f;
    static constexpr float kExpandDamping = 26.0f;
    static constexpr float kCollapseStiffness = 185.0f;
    static constexpr float kCollapseDamping = 27.0f;

    static constexpr float kLyricTransitionSec = 0.26f;
    static constexpr float kBlinkCloseSec = 0.065f;
    static constexpr float kBlinkOpenSec = 0.110f;

    static LRESULT CALLBACK RenderWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK HitWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleRenderMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleHitMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    // 共享设备渲染资源
    bool CreateRenderResources();
    void ReleaseRenderResources();
    bool BindBackBuffer();
    bool EnsureExpandedCache(UINT widthPx, UINT heightPx);
    void ReleaseExpandedCache();
    bool EnsureTabStripTextures(UINT widthPx, UINT heightPx);
    void ReleaseTabStripTextures();
    void RenderTabStripWithLens(float totalScale);
    bool CreateTextFormats();

    // 布局、碰撞窗与状态机
    float EffectiveScale() const;
    D2D1_RECT_F CurrentCapsuleRectDip() const;
    float CurrentCapsuleRadiusDip() const;
    D2D1_RECT_F TargetCapsuleRectDip() const;
    float TargetCapsuleRadiusDip() const;
    static float SdRoundedBox(float px, float py, float halfW, float halfH, float radius);
    bool IsPointInCurrentCapsule(float dipX, float dipY) const;
    bool IsAltPassThroughActive() const;
    void SyncIslandHitRegion(bool force = false);
    void AuditIslandPassThrough(const char* reason) const;
    void SetHitWindowPassThrough(bool passThrough);
    void UpdateTargetState();
    void EnterExpandedState(bool autoSelectMusicTab = true);
    void RequestCollapseState();
    void SwitchTab(Tab newTab);
    void ApplyScreenshotYield(HWND screenshotHwnd);

    // 系统状态、时钟、电量、性能与专注钟
    void RefreshPowerStatus();
    void RefreshCompactClockText();
    void ScheduleMinuteClockTimer();
    void SyncSysPerfTimer();
    void SampleSystemPerformance();
    void ShowToast(const std::wstring& msg, UINT durationMs = 2400);
    void RegisterMouseRawInput(bool enable);
    void ScheduleNextPetBlink();
    void UpdatePetGazeFromGlobalCursor();
    void MarkCursorActivity();

    // 媒体与歌词驱动
    void OnMediaServiceUpdated();
    void UpdateLyricsAndAudioState(float dt);
    float MeasureTextWidthDip(const std::wstring& text, IDWriteTextFormat* fmt) const;

    // 渲染（iOS 原生黑曜石机身 + 苹果级高对比排版）
    void RenderFrame();
    void DrawIosObsidianShell(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float radius, float alpha);
    void DrawCompactContent(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float alpha, float scale);
    void DrawMusicBarContent(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float alpha, float scale);
    void DrawExpandedCard(ID2D1DeviceContext* dc, const D2D1_RECT_F& cardRect, float alpha);
    void DrawTabBar(ID2D1DeviceContext* dc, const D2D1_RECT_F& cardRect, float alpha);
    void DrawOverviewTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& body, float alpha);
    void DrawMusicTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& body, float alpha);
    void DrawClipboardTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& body, float alpha);
    void DrawNotesTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& body, float alpha);
    void DrawAiQuotaTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& body, float alpha);
    void DrawMailTab(ID2D1DeviceContext* dc, const D2D1_RECT_F& body, float alpha);
    void DrawCompanionPet(ID2D1DeviceContext* dc, float cx, float cy, float radius, float alpha);
    void DrawBatteryBadge(ID2D1DeviceContext* dc, float rightX, float centerY, float alpha);
    void DrawAudioVisualizer(ID2D1DeviceContext* dc, float x, float cy, float maxH, float alpha, D2D1_COLOR_F accent);
    void DrawScrollingLyricSingleLine(
        ID2D1DeviceContext* dc,
        const D2D1_RECT_F& box,
        const std::wstring& text,
        float alpha,
        float offsetY,
        float scrollOffsetPx);

    // 展开大卡交互区域与事件分发
    D2D1_RECT_F TabRect(const D2D1_RECT_F& cardRect, int index) const;
    D2D1_RECT_F PinBtnRect(const D2D1_RECT_F& cardRect) const;
    D2D1_RECT_F ContentBodyRect(const D2D1_RECT_F& cardRect) const;
    D2D1_RECT_F MusicSeekBarHitRect(const D2D1_RECT_F& body) const;
    D2D1_RECT_F MusicPrevBtnRect(const D2D1_RECT_F& body) const;
    D2D1_RECT_F MusicPlayBtnRect(const D2D1_RECT_F& body) const;
    D2D1_RECT_F MusicNextBtnRect(const D2D1_RECT_F& body) const;

    void HandleClick(float dipX, float dipY);
    void HandleWheel(int delta);
    void HandleMusicSeekDrag(float dipX);

    AppContext* m_ctx = nullptr;
    HWND m_renderHwnd = nullptr; // 纯渲染窗（永久 WS_EX_TRANSPARENT，固定画布零 Resize）
    HWND m_hitHwnd = nullptr;    // 纯交互碰撞窗（空 DComp Target + SetWindowRgn 严格贴合当前胶囊）

    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2dContext;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_targetBitmap;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_dcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_dcompVisual;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_hitDcompTarget;

    // 展开态专属离屏缓存（收起完成后立即释放）
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_expandedCacheTex;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_expandedCacheD2dBmp;
    UINT m_expandedCacheW = 0;
    UINT m_expandedCacheH = 0;

    // 灵动岛顶部 Tab 栏局部离屏纹理 + 复用底栏同款 LiquidGlassLensEffect（零桌面抓屏）
    LiquidGlassLensEffect m_tabLensEffect;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_tabStripTex;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_tabStripSRV;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_tabStripD2dBmp;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_tabLensOutTex;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> m_tabLensOutRTV;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_tabLensOutD2dBmp;
    UINT m_tabStripW = 0;
    UINT m_tabStripH = 0;
    bool m_tabLensInited = false;
    bool m_tabLensReady = false;

    // 字体资源（Apple SF / Segoe UI Variable 极简层次）
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_compactTextFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_lyricBarFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_tabFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_bigClockFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_titleFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_bodyFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_subFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_centerBoldFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_centerSubFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_microFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_iconFmt;

    // 岛仔全能数据存储
    ClipboardStore m_clipboard;
    NotesStore m_notes;
    HydrationStore m_hydration;

    // 几何与窗口状态
    RECT m_monitorRect{};
    float m_dpiScale = 1.0f;
    float m_uiScale = 1.0f;
    int m_overlayX = 0;
    int m_overlayY = 0;
    int m_overlayW = 0;
    int m_overlayH = 0;
    int m_lastHitX = 0;
    int m_lastHitY = 0;
    int m_lastHitW = 0;
    int m_lastHitH = 0;
    int m_lastHitR = 0;
    bool m_hitPassThroughApplied = false;
    bool m_isLightTheme = false;

    // 状态机与交互状态
    IslandState m_state = IslandState::Compact;
    Tab m_activeTab = Tab::Overview;
    bool m_pinned = false;
    bool m_wasAnimating = false;
    ULONGLONG m_expandOutsideSinceMs = 0;
    int m_lastLoggedHitState = -1;
    bool m_isExpandingMotion = false;
    bool m_fullscreenHidden = false;
    bool m_screenshotYielded = false;
    bool m_altPassThrough = false;
    bool m_trackingMouse = false;
    bool m_cursorInsideCapsule = false;
    bool m_hoverExpandArmed = false;
    bool m_hoverOutGraceArmed = false;
    bool m_draggingSeek = false;
    bool m_seekHovered = false;
    int m_hoveredTab = -1;
    int m_hoveredButton = -1; // 0=prev, 1=play/pause, 2=next
    int m_pressedButton = -1;
    bool m_dirty = true;
    bool m_rawInputRegistered = false;
    ULONGLONG m_lastCursorMoveMs = 0;
    bool m_idleSuspended = false;

    // 240Hz 固定微步长累加器与弹簧
    float m_physicsAccum = 0.0f;
    SpringValue m_width{ 188.0f, 188.0f, 0.0f };
    SpringValue m_height{ kCompactH, kCompactH, 0.0f };
    SpringValue m_radius{ 16.0f, 16.0f, 0.0f };
    SpringValue m_fullscreenSlideY{ 0.0f, 0.0f, 0.0f };
    SpringValue m_altAlpha{ 1.0f, 1.0f, 0.0f };

    SpringValue m_compactAlpha{ 1.0f, 1.0f, 0.0f };
    SpringValue m_musicBarAlpha{ 0.0f, 0.0f, 0.0f };
    SpringValue m_expandedAlpha{ 0.0f, 0.0f, 0.0f };
    SpringValue m_tabPillX{ 0.0f, 0.0f, 0.0f };
    SpringValue m_seekThickness{ 5.0f, 5.0f, 0.0f };
    SpringValue m_btnScale[3]{ { 1.0f, 1.0f, 0.0f }, { 1.0f, 1.0f, 0.0f }, { 1.0f, 1.0f, 0.0f } };

    // 纯矢量陪伴形象
    bool m_petEnabled = true;
    bool m_petHovered = false;
    bool m_petBlinking = false;
    bool m_petDoubleBlinkPending = false;
    float m_petBlinkElapsed = 0.0f;
    float m_petBlinkClosure = 0.0f;
    SpringValue m_petLookX{ 0.0f, 0.0f, 0.0f };
    SpringValue m_petLookY{ 0.0f, 0.0f, 0.0f };
    SpringValue m_petTilt{ 0.0f, 0.0f, 0.0f };
    SpringValue m_petSmile{ 0.0f, 0.0f, 0.0f };
    float m_petCenterDipX = 0.0f;
    float m_petCenterDipY = 0.0f;
    float m_petRadiusDip = 9.0f;
    float m_petMusicBouncePhase = 0.0f;

    // 电量、时钟、性能、番茄专注钟、Toast
    bool m_hasBattery = false;
    bool m_isCharging = false;
    int m_batteryPercent = 100;
    std::wstring m_compactTimeText;
    std::wstring m_compactDateText;
    std::wstring m_toastText;

    float m_cpuPercent = 0.0f;
    float m_ramPercent = 0.0f;
    float m_ramUsedGb = 0.0f;
    float m_ramTotalGb = 0.0f;
    ULONGLONG m_prevCpuIdle = 0;
    ULONGLONG m_prevCpuKernel = 0;
    ULONGLONG m_prevCpuUser = 0;

    bool m_focusRunning = false;
    bool m_focusBreakMode = false;
    int m_focusRemainSec = 25 * 60;

    // 列表滚动与待办输入
    int m_clipScroll = 0;
    int m_noteScroll = 0;
    int m_aiScroll = 0;
    int m_mailScroll = 0;

    // 实时歌词与音频律动
    int m_lastLyricIndex = -2;
    std::wstring m_prevLyricLine;
    std::wstring m_currLyricLine;
    std::wstring m_nextLyricLine;
    std::wstring m_outgoingLyricLine;
    float m_lyricTransition = 1.0f;
    float m_lyricMarqueePhase = 0.0f;
    float m_musicBarDesiredW = 336.0f;
    float m_vizTime = 0.0f;
    float m_vizBars[4]{ 0.25f, 0.55f, 0.40f, 0.30f };

    float m_mouseDipX = -1000.0f;
    float m_mouseDipY = -1000.0f;

    int m_lastShowClock = -1;
    int m_lastShowBattery = -1;
    int m_lastShowLyric = -1;
};

} // namespace lg
