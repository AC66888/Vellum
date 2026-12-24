#pragma once

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace lg {

// Genie 最小化/还原动画。
// 完全外部实现：WinEvent 钩子监听最小化事件 → PrintWindow 抓帧 → 独立分层窗口逐带梯形收窄播放。
// 不注入、不共享内存、不影响目标窗口生命周期。抓帧失败时静默跳过（系统默认动画接管）。
class DockGenie {
public:
    // 最小化目标点（屏幕坐标），由 DockModule 提供为图标中心
    using TargetProvider = std::function<POINT(HWND minimizedWindow)>;

    void Init(TargetProvider provider);
    void Shutdown();

    bool IsActive() const { return m_active; }

    // 供窗口过程回调
    void RenderFrame();
    void PollForeground();

private:
    static void CALLBACK WinEventProc(
        HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG idObject, LONG idChild, DWORD threadId, DWORD ms);
    void OnMinimizeEvent(HWND hwnd);

    bool CaptureWindow(HWND hwnd);
    bool BuildSrcFromCache(HWND hwnd);
    void StartAnimation(RECT fromRect, POINT toPoint);
    void StopAnimation();
    void EnsureLayeredWindow(int width, int height);

    TargetProvider m_targetProvider;
    HWINEVENTHOOK m_hook = nullptr;
    HWINEVENTHOOK m_fgHook = nullptr;
    HWND m_pollHwnd = nullptr;     // message-only 窗口，用来跑轮询定时器
    HWND m_cacheHwnd = nullptr;    // 预抓帧对应的窗口

    HWND m_layeredHwnd = nullptr;
    int m_layerW = 0;
    int m_layerH = 0;

    HBITMAP m_srcBitmap = nullptr;
    HDC m_srcDc = nullptr;
    int m_srcW = 0;
    int m_srcH = 0;

    HDC m_canvasDc = nullptr;
    HBITMAP m_canvasBitmap = nullptr;
    void* m_canvasBits = nullptr;
    HDC m_alphaDc = nullptr;
    HBITMAP m_alphaBitmap = nullptr;

    RECT m_fromRect{};
    POINT m_toPoint{};
    float m_progress = 0.0f;
    float m_duration = 0.45f;
    bool m_active = false;
    bool m_isRestore = false;
    int m_frameCount = 0;

    LARGE_INTEGER m_lastTick{};
    LARGE_INTEGER m_lastPollTick{};
    LARGE_INTEGER m_freq{};

    std::atomic<bool> m_shuttingDown{ false };
    std::atomic<bool> m_captureInFlight{ false };
    std::mutex m_cacheMutex;
    HWND m_bgHwnd = nullptr;
    int m_bgW = 0;
    int m_bgH = 0;
    RECT m_bgRect{};
    std::vector<uint32_t> m_bgPixels;
};

} // namespace lg