#pragma once

#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace lg {

class BrightnessController {
public:
    BrightnessController() = default;
    ~BrightnessController();

    BrightnessController(const BrightnessController&) = delete;
    BrightnessController& operator=(const BrightnessController&) = delete;

    void Initialize(HWND notifyHwnd, UINT notifyMsg);
    void Shutdown();

    bool IsSupported() const { return m_supported.load(std::memory_order_acquire); }
    int BrightnessPercent() const { return m_currentPercent.load(std::memory_order_acquire); }

    // 异步防抖写入（绝不阻塞 UI 渲染线程）
    void SetBrightnessAsync(int percent);

private:
    void WorkerLoop();

    HWND m_notifyHwnd = nullptr;
    UINT m_notifyMsg = 0;

    std::atomic<bool> m_stop{ false };
    std::atomic<bool> m_supported{ false };
    std::atomic<int> m_currentPercent{ 50 };
    std::atomic<int> m_pendingPercent{ -1 };

    std::mutex m_mtx;
    std::condition_variable m_cv;
    std::thread m_worker;
};

} // namespace lg
