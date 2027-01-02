#pragma once

#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace lg {

struct DisplayBrightnessInfo {
    std::wstring name;
    bool isInternal = false;
    int percent = 50;
};

class BrightnessController {
public:
    BrightnessController() = default;
    ~BrightnessController();

    BrightnessController(const BrightnessController&) = delete;
    BrightnessController& operator=(const BrightnessController&) = delete;

    void Initialize(HWND notifyHwnd, UINT notifyMsg);
    void Shutdown();

    void AddListener(void* token, std::function<void()> cb);
    void RemoveListener(void* token);
    void HandleHostNotify();

    bool IsSupported() const { return m_supported.load(std::memory_order_acquire); }
    int BrightnessPercent() const { return m_currentPercent.load(std::memory_order_acquire); }
    std::vector<DisplayBrightnessInfo> Displays() const;

    // 全局异步调亮（联动内置屏 WMI + 所有外接屏 DDC/CI）
    void SetBrightnessAsync(int percent);
    // 按索引独立调节单块显示器（0 = 内置屏或主外接屏）
    void SetDisplayBrightnessAsync(int displayIndex, int percent);
    // 显示器热插拔时重新枚举
    void RefreshDisplaysAsync();

private:
    void WorkerLoop();
    void NotifyListeners();

    HWND m_notifyHwnd = nullptr;
    UINT m_notifyMsg = 0;

    std::atomic<bool> m_stop{ false };
    std::atomic<bool> m_supported{ false };
    std::atomic<int> m_currentPercent{ 50 };

    mutable std::mutex m_mtx;
    std::condition_variable m_cv;
    int m_pendingAllPercent = -1;
    int m_pendingSingleIndex = -1;
    int m_pendingSinglePercent = -1;
    bool m_refreshRequested = false;
    std::vector<DisplayBrightnessInfo> m_displays;
    std::thread m_worker;
    std::vector<std::pair<void*, std::function<void()>>> m_listeners;
};

} // namespace lg
