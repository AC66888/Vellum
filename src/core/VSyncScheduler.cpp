#include "core/VSyncScheduler.h"

#include <dwmapi.h>

namespace lg {

VSyncScheduler::~VSyncScheduler() {
    Shutdown();
}

bool VSyncScheduler::Initialize(HWND targetHwnd, UINT frameMessage) {
    m_targetHwnd = targetHwnd;
    m_frameMessage = frameMessage;
    m_stop.store(false, std::memory_order_release);
    m_animating.store(false, std::memory_order_release);
    m_suspended.store(false, std::memory_order_release);
    m_framePending.store(false, std::memory_order_release);

    m_wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!m_wakeEvent) {
        return false;
    }

    m_worker = std::thread(&VSyncScheduler::WorkerLoop, this);
    return true;
}

void VSyncScheduler::Shutdown() {
    m_stop.store(true, std::memory_order_release);
    m_animating.store(false, std::memory_order_release);
    if (m_wakeEvent) {
        SetEvent(m_wakeEvent);
    }
    if (m_worker.joinable()) {
        m_worker.join();
    }
    if (m_wakeEvent) {
        CloseHandle(m_wakeEvent);
        m_wakeEvent = nullptr;
    }
}

void VSyncScheduler::RequestFrame() {
    if (m_suspended.load(std::memory_order_acquire)) {
        return;
    }
    bool wasAnimating = m_animating.exchange(true, std::memory_order_acq_rel);
    if (!wasAnimating && m_wakeEvent) {
        SetEvent(m_wakeEvent);
    }
}

void VSyncScheduler::StopAnimating() {
    m_animating.store(false, std::memory_order_release);
}

void VSyncScheduler::SetSuspended(bool suspended) {
    bool prev = m_suspended.exchange(suspended, std::memory_order_acq_rel);
    if (suspended) {
        m_animating.store(false, std::memory_order_release);
    } else if (prev) {
        // 退出全屏/唤醒时主动推动一帧让恢复淡入和界面重绘不漏帧
        m_animating.store(true, std::memory_order_release);
        if (m_wakeEvent) {
            SetEvent(m_wakeEvent);
        }
    }
}

void VSyncScheduler::NotifyFrameHandled() {
    m_framePending.store(false, std::memory_order_release);
}

VSyncScheduler::State VSyncScheduler::CurrentState() const {
    if (m_suspended.load(std::memory_order_acquire)) {
        return State::Suspended;
    }
    if (m_animating.load(std::memory_order_acquire)) {
        return State::Animating;
    }
    return State::Idle;
}

void VSyncScheduler::WorkerLoop() {
    while (!m_stop.load(std::memory_order_acquire)) {
        if (!m_animating.load(std::memory_order_acquire) ||
            m_suspended.load(std::memory_order_acquire)) {
            WaitForSingleObject(m_wakeEvent, INFINITE);
            continue;
        }

        // 模态菜单或消息阻塞期间主线程尚未消化上一帧时，休眠退避避免以 144/240Hz 空刷 DwmFlush
        if (m_framePending.load(std::memory_order_acquire)) {
            Sleep(16);
            continue;
        }

        // 与当前显示器刷新率精准同步（60/120/144/240Hz）；息屏/RDP 下 DwmFlush 失败时 33ms 温和退避避免 125Hz 空转
        HRESULT hr = DwmFlush();
        if (FAILED(hr)) {
            Sleep(33);
        }

        if (m_stop.load(std::memory_order_acquire)) {
            break;
        }
        if (!m_animating.load(std::memory_order_acquire) ||
            m_suspended.load(std::memory_order_acquire)) {
            continue;
        }

        bool expected = false;
        if (m_framePending.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            if (m_targetHwnd && !PostMessageW(m_targetHwnd, m_frameMessage, 0, 0)) {
                m_framePending.store(false, std::memory_order_release);
            }
        }
    }
}

} // namespace lg
