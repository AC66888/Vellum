#pragma once

#include <windows.h>
#include <objbase.h>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace lg {

// 轻量共享后台线程池：收敛零散 std::thread::detach()，统一初始化 COM MTA，空闲阻塞零 CPU，退出可控 join
class WorkerPool {
public:
    static constexpr size_t kDefaultThreads = 6;
    static constexpr size_t kMaxQueuedTasks = 384;

    static WorkerPool& Instance() {
        static WorkerPool pool;
        return pool;
    }

    explicit WorkerPool(size_t numThreads = kDefaultThreads)
        : m_targetThreads(numThreads > 0 ? numThreads : 1) {}

    ~WorkerPool() {
        Shutdown();
    }

    WorkerPool(const WorkerPool&) = delete;
    WorkerPool& operator=(const WorkerPool&) = delete;

    bool Post(std::function<void()> task) {
        if (!task) {
            return false;
        }
        std::lock_guard<std::mutex> lock(m_mtx);
        if (m_stopping) {
            return false;
        }
        EnsureStartedLocked();
        if (m_queue.size() >= kMaxQueuedTasks) {
            return false;
        }
        m_queue.push_back(std::move(task));
        m_cv.notify_one();
        return true;
    }

    bool IsStopping() const {
        std::lock_guard<std::mutex> lock(m_mtx);
        return m_stopping;
    }

    void Shutdown() {
        std::vector<std::thread> threads;
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            if (m_stopping && m_workers.empty()) {
                return;
            }
            m_stopping = true;
            m_queue.clear();
            threads.swap(m_workers);
        }
        m_cv.notify_all();
        for (auto& t : threads) {
            if (t.joinable()) {
                t.join();
            }
        }
    }

    // 仅供单元测试复原实例（全局单例仅退出时 Shutdown）
    void ResetForTest() {
        Shutdown();
        std::lock_guard<std::mutex> lock(m_mtx);
        m_stopping = false;
    }

    size_t ThreadCount() const {
        std::lock_guard<std::mutex> lock(m_mtx);
        return m_workers.size();
    }

    size_t PendingCount() const {
        std::lock_guard<std::mutex> lock(m_mtx);
        return m_queue.size();
    }

private:
    void EnsureStartedLocked() {
        if (!m_workers.empty()) {
            return;
        }
        m_workers.reserve(m_targetThreads);
        for (size_t i = 0; i < m_targetThreads; ++i) {
            m_workers.emplace_back([this]() { WorkerLoop(); });
        }
    }

    void WorkerLoop() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(m_mtx);
                m_cv.wait(lock, [this]() { return m_stopping || !m_queue.empty(); });
                if (m_stopping && m_queue.empty()) {
                    break;
                }
                task = std::move(m_queue.front());
                m_queue.pop_front();
            }
            try {
                if (task) {
                    task();
                }
            } catch (...) {
            }
        }
        if (SUCCEEDED(hrCom)) {
            CoUninitialize();
        }
    }

    size_t m_targetThreads = kDefaultThreads;
    mutable std::mutex m_mtx;
    std::condition_variable m_cv;
    std::deque<std::function<void()>> m_queue;
    std::vector<std::thread> m_workers;
    bool m_stopping = false;
};

} // namespace lg
