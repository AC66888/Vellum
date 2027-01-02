#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <dwrite_1.h>
#include <wrl/client.h>
#include <cstdint>
#include <string>
#include <vector>

namespace lg {

class AppContext;

// 融合「电影级景深大小字韵律文字PV（参考视频）」与「852wa/JIZURA 分镜平面构成」的原创全屏歌词引擎：
// - 取视频之精华：单句内逐字大小错落韵律（52pt~120pt 高对比宋体/行楷）、逐字微光依次点亮、
//   上一句 3D 景深退场虚化残留、镜头微倾运镜（±2.5°）、3x3 细网格漂浮半透专辑封面景深层
// - 取 JIZURA 之精华：一句一分镜构图切换（韵律横排 / 诗意竖排 / 对角分栏 / 行楷高潮）、
//   克制 1px 平面裁切角标、极简等宽时间码、入场瞬态微色散；去除廉价黑底大贴纸与杂乱特效
// - 顶层 WS_POPUP | WS_DISABLED + WS_EX_LAYERED | WS_EX_TRANSPARENT + HWND_BOTTOM，内核级 100% 穿透零卡顿
class LyricWidget final {
public:
    enum class MoodTheme : int {
        MoonlightInk = 0, // 月影银墨（冷月白 + 冰川青强调）
        WarmAmber    = 1, // 胶片暖金（象牙白 + 琥珀鎏金）
        RoseMist     = 2, // 绯雾微光（雪白 + 玫瑰粉金）
        JadeCinema   = 3, // 青瓷映画（玉白 + 翡翠微青）
        CoverSync    = 4  // 封面共鸣（随当前专辑封面色自动调和）
    };

    enum class SceneCut : int {
        CinemaRhythm  = 0, // 电影大小字韵律横排 + 镜头微倾
        VerticalPoem  = 1, // 东亚诗意大小字竖排 + 极细竖罫线
        DiagonalSplit = 2, // 对角双段大小字 + JIZURA 1px L型角标
        BrushClimax   = 3  // 小标宋 × 巨型华文行楷焦点字撞排
    };

    LyricWidget();
    ~LyricWidget();

    LyricWidget(const LyricWidget&) = delete;
    LyricWidget& operator=(const LyricWidget&) = delete;

    bool Create(AppContext& ctx);
    void Destroy();

    bool IsCreated() const { return m_hwnd != nullptr; }
    HWND Hwnd() const { return m_hwnd; }

    void CycleStyle();
    void RefreshConfig();
    std::wstring CurrentStyleName() const { return m_moodName; }

    void SetFullscreenHidden(bool hidden);
    void OnDesktopShown();
    void RefreshTheme(bool isLightTheme);
    void RefreshDisplayGeometry();
    void OnDeviceLost();
    void OnDeviceRestored();

private:
    // 单字韵律对象（实现视频中「曾(巨) 经(小) 受(大) 过一些(小) 伤害(大)」的灵魂排版）
    struct RhythmGlyph {
        std::wstring ch;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        float fontSize = 68.0f;
        float advanceW = 64.0f;
        float glyphH = 72.0f;
        float x = 0.0f;          // 相对整行中心的偏移 X
        float y = 0.0f;          // 相对基线的偏移 Y
        float revealAt = 0.0f;   // 逐字点亮进度阈值 (0..0.92)
        bool isAccent = false;   // 焦点关键字（染强调色 + 微光）
        bool isBrush = false;    // 是否使用华文行楷点睛
    };

    struct LineScene {
        std::vector<RhythmGlyph> glyphs;
        SceneCut cut = SceneCut::CinemaRhythm;
        float cameraTiltDeg = 0.0f;
        float anchorXNorm = 0.5f;
        float anchorYNorm = 0.46f;
        float totalW = 0.0f;
        float totalH = 0.0f;
    };

    static constexpr UINT_PTR kTimerIdFrame = 3101;
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool CreateRenderResources();
    void ReleaseRenderResources();
    bool BindBackBuffer();
    void SyncBounds(bool elevateAboveDesktop);

    void OnMediaUpdated();
    void StartAnimLoop();
    void StopAnimLoop();
    void ApplyMoodPalette(D2D1_COLOR_F coverAccent, bool hasCoverAccent);
    void BuildSceneForText(const std::wstring& text, SceneCut cut, int cutOrd, LineScene& outScene);
    void PlanNextCut(const std::wstring& text);
    void StepAnimation(float dt);
    void RebuildCurrentScene();
    void RenderFrame();

    void DrawFloatingGridCover(ID2D1DeviceContext* dc, float W, float H, float a);
    void DrawRecedingPrevScene(ID2D1DeviceContext* dc, float W, float H, float a);
    void DrawActiveScene(ID2D1DeviceContext* dc, float W, float H, float a);
    void DrawBottomKtvBar(ID2D1DeviceContext* dc, float W, float H, float a);
    void DrawMinimalHud(ID2D1DeviceContext* dc, float W, float H, float a);

    void DrawSoftFocusGlyph(ID2D1DeviceContext* dc, IDWriteTextLayout* layout,
                            D2D1_POINT_2F origin, D2D1_COLOR_F color, float alpha,
                            float blurPx);
    void DrawLuminousGlyph(ID2D1DeviceContext* dc, IDWriteTextLayout* layout,
                           D2D1_POINT_2F origin, D2D1_COLOR_F color, float alpha,
                           float glowAmount, float chromaPx);

    AppContext* m_ctx = nullptr;
    HWND m_hwnd = nullptr;
    bool m_allowElevate = false;

    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2dContext;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_targetBitmap;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_dcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_dcompVisual;

    // 多字号高对比优雅衬线（方正小标宋）+ 华文行楷花体点睛 + 极简等宽 HUD
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtSerifS;   // 50pt 韵律小字
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtSerifM;   // 72pt 韵律中字
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtSerifL;   // 96pt 韵律大字
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtSerifXL;  // 118pt 韵律巨字
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtBrushXL;  // 116pt 华文行楷焦点字
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtHudMono;  // 12pt Cascadia Mono
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtSubKaiti; // 18pt 华文楷体

    LineScene m_currScene;
    LineScene m_prevScene;
    bool m_hasPrevScene = false;

    Microsoft::WRL::ComPtr<IDWriteTextLayout> m_hudLayout;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> m_nextLayout;
    Microsoft::WRL::ComPtr<IDWriteTextLayout> m_transLayout;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtKtvMain;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fmtKtvSub;

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_shadowBrush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_fillBrush;

    int m_posX = 0;
    int m_posY = 0;
    int m_widthPx = 1920;
    int m_heightPx = 1080;
    UINT m_backBufW = 1920;
    UINT m_backBufH = 1080;
    float m_renderScale = 1.0f;
    float m_widthDip = 1280.0f;
    float m_heightDip = 720.0f;
    float m_dpiScale = 1.0f;

    bool m_fullscreenHidden = false;
    bool m_visible = false;
    bool m_animActive = false;
    bool m_manualMoodOverride = false;
    uint64_t m_lastTickMs = 0;

    MoodTheme m_mood = MoodTheme::CoverSync;
    std::wstring m_moodName;
    D2D1_COLOR_F m_inkColor = D2D1::ColorF(0.97f, 0.98f, 1.00f, 1.0f);
    D2D1_COLOR_F m_accentColor = D2D1::ColorF(0.68f, 0.88f, 1.00f, 1.0f);
    D2D1_COLOR_F m_targetAccent = D2D1::ColorF(0.68f, 0.88f, 1.00f, 1.0f);
    D2D1_COLOR_F m_chromaA = D2D1::ColorF(0.96f, 0.72f, 0.36f, 1.0f);
    D2D1_COLOR_F m_chromaB = D2D1::ColorF(0.32f, 0.90f, 1.00f, 1.0f);

    // 漂浮 3x3 网格专辑封面的平滑镜头坐标
    float m_coverXNorm = 0.74f;
    float m_coverYNorm = 0.44f;
    float m_coverTargetX = 0.74f;
    float m_coverTargetY = 0.44f;
    float m_coverTiltDeg = 3.2f;
    float m_coverTargetTilt = 3.2f;

    // 镜头整体微倾角平滑插值
    float m_camTiltDeg = 0.0f;

    float m_masterAlpha = 0.0f;
    float m_phaseSec = 0.0f;
    float m_cutElapsed = 1.0f;
    float m_smoothProgress = 0.0f;

    SceneCut m_currCut = SceneCut::CinemaRhythm;
    int m_lastLyricIdx = -2;
    int m_cutIndex = 0;
    std::wstring m_lastTrackKey;
    std::wstring m_currText;
    std::wstring m_currTrans;
    std::wstring m_nextText;
    std::wstring m_cachedHud;
    int m_lyricMode = 0; // 0=全屏电影 PV, 1=桌面底部 KTV 双语字幕
    bool m_showTranslation = true;
};

} // namespace lg
