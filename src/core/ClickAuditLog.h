#pragma once

#include <windows.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace lg {

// 非阻塞异步审计日志：热路径仅内存入队（<5us，零磁盘 IO），后台线程每 200ms 批量落盘
class ClickAuditLog {
public:
    static ClickAuditLog& Instance() {
        static ClickAuditLog inst;
        return inst;
    }

    ~ClickAuditLog() {
        Shutdown();
    }

    void Init() {
        std::lock_guard<std::mutex> lock(m_mtx);
        if (m_inited) return;
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        m_logPath = (std::filesystem::path(exePath).parent_path() / L"debug_click_audit.log").wstring();
        {
            std::ofstream ofs(std::filesystem::path(m_logPath), std::ios::binary | std::ios::trunc);
        }
        m_inited = true;
        m_stop.store(false, std::memory_order_release);
        m_writer = std::thread(&ClickAuditLog::WriterLoop, this);
        EnqueueLocked("AUDIT", "=== LiquidGlass Click & Heartbeat Audit Started (PID=%lu) ===", GetCurrentProcessId());
    }

    void Shutdown() {
        if (!m_inited) return;
        m_stop.store(true, std::memory_order_release);
        if (m_writer.joinable()) {
            m_writer.join();
        }
        FlushPending();
        m_inited = false;
    }

    void Log(const char* tag, const char* fmt, ...) {
        if (!m_inited) return;
        char msgBuf[1024]{};
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msgBuf, sizeof(msgBuf), fmt, ap);
        va_end(ap);
        std::lock_guard<std::mutex> lock(m_mtx);
        if (!m_inited) return;
        EnqueueRawLocked(tag, msgBuf);
    }

    void LogWindowState(const char* name, HWND hwnd, const char* extra = "") {
        if (!hwnd) {
            Log("WIN", "%-22s hwnd=NULL %s", name, extra);
            return;
        }
        RECT r{};
        GetWindowRect(hwnd, &r);
        RECT rb{};
        const int rgnType = GetWindowRgnBox(hwnd, &rb);
        const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        const BOOL vis = IsWindowVisible(hwnd);
        BYTE alpha = 255;
        DWORD lwaFlags = 0;
        const BOOL hasLwa = GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &lwaFlags);
        Log("WIN", "%-22s hwnd=0x%p vis=%d ex=0x%08llX(trans=%d,lay=%d,noredir=%d) lwa=%d(a=%u) rect=(%ld,%ld)-(%ld,%ld)[%ldx%ld] rgn=%d(%ld,%ld,%ld,%ld) %s",
            name,
            static_cast<void*>(hwnd),
            vis ? 1 : 0,
            static_cast<unsigned long long>(ex),
            (ex & WS_EX_TRANSPARENT) ? 1 : 0,
            (ex & WS_EX_LAYERED) ? 1 : 0,
            (ex & WS_EX_NOREDIRECTIONBITMAP) ? 1 : 0,
            hasLwa ? 1 : 0,
            static_cast<unsigned>(alpha),
            r.left, r.top, r.right, r.bottom,
            r.right - r.left, r.bottom - r.top,
            rgnType, rb.left, rb.top, rb.right, rb.bottom,
            extra);
    }

    void AuditVisibleClickableWindows(const char* reason) {
        struct Ctx {
            ClickAuditLog* self;
            int count = 0;
        } ctx{ this, 0 };
        Log("GHOST_AUDIT", "=== Begin (%s) ===", reason ? reason : "");
        EnumThreadWindows(GetCurrentThreadId(), [](HWND h, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(lp);
            if (!IsWindowVisible(h)) return TRUE;
            const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
            if ((ex & WS_EX_TRANSPARENT) != 0) return TRUE;
            wchar_t cls[96]{};
            GetClassNameW(h, cls, ARRAYSIZE(cls));
            RECT r{};
            GetWindowRect(h, &r);
            RECT rb{};
            const int rgnType = GetWindowRgnBox(h, &rb);
            c->self->Log("GHOST_AUDIT", "  [%d] class=%ls hwnd=0x%p rect=(%ld,%ld)-(%ld,%ld)[%ldx%ld] rgn=%d(%ld,%ld,%ld,%ld) ex=0x%08llX",
                c->count++,
                cls,
                static_cast<void*>(h),
                r.left, r.top, r.right, r.bottom,
                r.right - r.left, r.bottom - r.top,
                rgnType, rb.left, rb.top, rb.right, rb.bottom,
                static_cast<unsigned long long>(ex));
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));
        Log("GHOST_AUDIT", "=== End (%s) visibleClickable=%d ===", reason ? reason : "", ctx.count);
    }

    std::atomic<uint64_t> uiHeartbeat{ 0 };
    std::atomic<ULONGLONG> lastHeartbeatMs{ 0 };
    std::atomic<const char*> uiStage{ "init" };

private:
    void EnqueueLocked(const char* tag, const char* fmt, ...) {
        char msgBuf[1024]{};
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msgBuf, sizeof(msgBuf), fmt, ap);
        va_end(ap);
        EnqueueRawLocked(tag, msgBuf);
    }

    void EnqueueRawLocked(const char* tag, const char* msg) {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        char prefix[64]{};
        snprintf(prefix, sizeof(prefix), "[%02u:%02u:%02u.%03u][%s] ",
                 st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, tag);
        std::string line;
        line.reserve(64 + strlen(msg) + 2);
        line.append(prefix);
        line.append(msg);
        line.append("\r\n");
        if (m_queue.size() < 2048) {
            m_queue.push_back(std::move(line));
        }
    }

    void FlushPending() {
        std::vector<std::string> batch;
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            if (m_queue.empty()) return;
            batch.swap(m_queue);
        }
        std::ofstream ofs(std::filesystem::path(m_logPath), std::ios::binary | std::ios::app);
        if (!ofs.is_open()) return;
        for (const auto& line : batch) {
            ofs.write(line.data(), static_cast<std::streamsize>(line.size()));
        }
    }

    void WriterLoop() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        while (!m_stop.load(std::memory_order_acquire)) {
            Sleep(200);
            FlushPending();
        }
        FlushPending();
    }

    std::mutex m_mtx;
    std::wstring m_logPath;
    std::vector<std::string> m_queue;
    std::atomic<bool> m_stop{ false };
    std::thread m_writer;
    bool m_inited = false;
};

} // namespace lg
