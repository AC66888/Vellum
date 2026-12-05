#include "modules/control_center/BrightnessController.h"

#include <physicalmonitorenumerationapi.h>
#include <highlevelmonitorconfigurationapi.h>
#include <algorithm>
#include <chrono>
#include <vector>

namespace lg {

BrightnessController::~BrightnessController() {
    Shutdown();
}

void BrightnessController::Initialize(HWND notifyHwnd, UINT notifyMsg) {
    Shutdown();
    m_notifyHwnd = notifyHwnd;
    m_notifyMsg = notifyMsg;
    m_stop.store(false, std::memory_order_release);
    m_supported.store(false, std::memory_order_release);
    m_pendingPercent.store(-1, std::memory_order_release);

    m_worker = std::thread(&BrightnessController::WorkerLoop, this);
}

void BrightnessController::Shutdown() {
    m_stop.store(true, std::memory_order_release);
    m_cv.notify_all();
    if (m_worker.joinable()) {
        m_worker.join();
    }
    m_notifyHwnd = nullptr;
}

void BrightnessController::SetBrightnessAsync(int percent) {
    percent = std::clamp(percent, 0, 100);
    m_currentPercent.store(percent, std::memory_order_release);
    if (!m_supported.load(std::memory_order_acquire)) {
        return;
    }
    m_pendingPercent.store(percent, std::memory_order_release);
    m_cv.notify_one();
}

void BrightnessController::WorkerLoop() {
    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    DWORD count = 0;
    std::vector<PHYSICAL_MONITOR> monitors;

    if (GetNumberOfPhysicalMonitorsFromHMONITOR(hMon, &count) && count > 0) {
        monitors.resize(count);
        if (!GetPhysicalMonitorsFromHMONITOR(hMon, count, monitors.data())) {
            monitors.clear();
        }
    }

    DWORD minB = 0;
    DWORD curB = 50;
    DWORD maxB = 100;
    bool supported = false;

    if (!monitors.empty()) {
        if (GetMonitorBrightness(monitors[0].hPhysicalMonitor, &minB, &curB, &maxB) && maxB > minB) {
            supported = true;
            int pct = static_cast<int>((curB - minB) * 100 / (maxB - minB));
            m_currentPercent.store(std::clamp(pct, 0, 100), std::memory_order_release);
        }
    }

    m_supported.store(supported, std::memory_order_release);
    if (m_notifyHwnd && !m_stop.load(std::memory_order_acquire)) {
        PostMessageW(m_notifyHwnd, m_notifyMsg, 0, 0);
    }

    while (supported && !m_stop.load(std::memory_order_acquire)) {
        std::unique_lock<std::mutex> lock(m_mtx);
        m_cv.wait(lock, [this]() {
            return m_stop.load(std::memory_order_acquire) ||
                   m_pendingPercent.load(std::memory_order_acquire) >= 0;
        });
        if (m_stop.load(std::memory_order_acquire)) {
            break;
        }
        // 40ms 防抖合并快速拖动，避免 DDC/CI I2C 总线拥堵
        m_cv.wait_for(lock, std::chrono::milliseconds(40), [this]() {
            return m_stop.load(std::memory_order_acquire);
        });
        if (m_stop.load(std::memory_order_acquire)) {
            break;
        }

        int targetPct = m_pendingPercent.exchange(-1, std::memory_order_acq_rel);
        lock.unlock();

        if (targetPct >= 0) {
            DWORD val = minB + static_cast<DWORD>(targetPct) * (maxB - minB) / 100;
            for (const auto& m : monitors) {
                SetMonitorBrightness(m.hPhysicalMonitor, val);
            }
        }
    }

    if (!monitors.empty()) {
        DestroyPhysicalMonitors(static_cast<DWORD>(monitors.size()), monitors.data());
    }
}

} // namespace lg
