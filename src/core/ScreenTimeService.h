#pragma once

#include <windows.h>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace lg {

struct AppUsageEntry {
    std::wstring appName;
    uint64_t seconds = 0;
};

struct ScreenTimeSummary {
    uint64_t totalSeconds = 0;
    std::vector<AppUsageEntry> topApps;
};

class ScreenTimeService {
public:
    ScreenTimeService() = default;
    ~ScreenTimeService();

    ScreenTimeService(const ScreenTimeService&) = delete;
    ScreenTimeService& operator=(const ScreenTimeService&) = delete;

    void Initialize();
    void Shutdown();

    // 仅由 SetWinEventHook / 锁屏 / 息屏事件驱动调用，零轮询
    void OnForegroundChanged(HWND fgHwnd);
    void SetPaused(bool paused);

    ScreenTimeSummary GetTodaySummary(size_t topN = 5);

private:
    void LoadToday();
    void SaveNow();
    void FlushCurrentElapsed();
    void CheckDateRollover();
    static std::wstring GetTodayDateKey();
    static std::wstring ResolveFriendlyAppName(HWND hwnd);

    std::wstring m_filePath;
    std::wstring m_currentDate;
    std::wstring m_activeApp;
    ULONGLONG m_lastTickMs = 0;
    ULONGLONG m_lastSaveTickMs = 0;
    bool m_paused = false;

    std::unordered_map<std::wstring, uint64_t> m_todayUsage;
};

} // namespace lg
