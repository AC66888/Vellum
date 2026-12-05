#pragma once

#include <windows.h>
#include <atomic>
#include <thread>

namespace lg {

class VSyncScheduler {
public:
    enum class State {
        Idle,
        Animating,
        Suspended
    };

    VSyncScheduler() = default;
    ~VSyncScheduler();

    VSyncScheduler(const VSyncScheduler&) = delete;
    VSyncScheduler& operator=(const VSyncScheduler&) = delete;

    bool Initialize(HWND targetHwnd, UINT frameMessage);
    void Shutdown();

    void RequestFrame();
    void StopAnimating();
    void SetSuspended(bool suspended);
    void NotifyFrameHandled();

    State CurrentState() const;

private:
    void WorkerLoop();

    HWND m_targetHwnd = nullptr;
    UINT m_frameMessage = 0;
    HANDLE m_wakeEvent = nullptr;

    std::atomic<bool> m_stop{ false };
    std::atomic<bool> m_animating{ false };
    std::atomic<bool> m_suspended{ false };
    std::atomic<bool> m_framePending{ false };

    std::thread m_worker;
};

} // namespace lg
