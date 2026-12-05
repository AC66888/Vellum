#include "core/ScreenTimeService.h"
#include "core/ConfigManager.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>

namespace lg {

using json = nlohmann::json;

ScreenTimeService::~ScreenTimeService() {
    Shutdown();
}

void ScreenTimeService::Initialize() {
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::filesystem::path dir = std::filesystem::path(exePath).parent_path();
    m_filePath = (dir / L"screentime.json").wstring();

    m_currentDate = GetTodayDateKey();
    m_lastTickMs = GetTickCount64();
    m_lastSaveTickMs = m_lastTickMs;
    m_paused = false;

    LoadToday();
    m_activeApp = ResolveFriendlyAppName(GetForegroundWindow());
}

void ScreenTimeService::Shutdown() {
    FlushCurrentElapsed();
    SaveNow();
    m_activeApp.clear();
}

std::wstring ScreenTimeService::GetTodayDateKey() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[16]{};
    swprintf_s(buf, L"%04u-%02u-%02u", st.wYear, st.wMonth, st.wDay);
    return buf;
}

std::wstring ScreenTimeService::ResolveFriendlyAppName(HWND hwnd) {
    if (!hwnd || !IsWindowVisible(hwnd)) {
        return {};
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) {
        return {};
    }

    wchar_t cls[64]{};
    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
    if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
        wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0) {
        return {};
    }

    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) {
        return {};
    }

    wchar_t path[MAX_PATH]{};
    DWORD size = MAX_PATH;
    std::wstring name;
    if (QueryFullProcessImageNameW(hProc, 0, path, &size)) {
        name = std::filesystem::path(path).stem().wstring();
    }
    CloseHandle(hProc);

    if (name == L"LockApp" || name == L"SearchHost" || name == L"StartMenuExperienceHost" || name == L"ShellExperienceHost") {
        return {};
    }
    return name;
}

void ScreenTimeService::CheckDateRollover() {
    std::wstring today = GetTodayDateKey();
    if (today != m_currentDate) {
        SaveNow();
        m_currentDate = std::move(today);
        m_todayUsage.clear();
    }
}

void ScreenTimeService::FlushCurrentElapsed() {
    ULONGLONG now = GetTickCount64();
    if (m_lastTickMs > 0 && now > m_lastTickMs && !m_paused && !m_activeApp.empty()) {
        uint64_t deltaSec = (now - m_lastTickMs) / 1000;
        if (deltaSec > 0 && deltaSec <= 3600) {
            m_todayUsage[m_activeApp] += deltaSec;
        }
    }
    m_lastTickMs = now;
}

void ScreenTimeService::OnForegroundChanged(HWND fgHwnd) {
    CheckDateRollover();
    FlushCurrentElapsed();
    m_activeApp = ResolveFriendlyAppName(fgHwnd);

    ULONGLONG now = GetTickCount64();
    if (now - m_lastSaveTickMs >= 30000) {
        SaveNow();
        m_lastSaveTickMs = now;
    }
}

void ScreenTimeService::SetPaused(bool paused) {
    if (paused == m_paused) {
        return;
    }
    CheckDateRollover();
    FlushCurrentElapsed();
    m_paused = paused;
    if (paused) {
        SaveNow();
    } else {
        m_activeApp = ResolveFriendlyAppName(GetForegroundWindow());
        m_lastTickMs = GetTickCount64();
    }
}

ScreenTimeSummary ScreenTimeService::GetTodaySummary(size_t topN) {
    CheckDateRollover();
    FlushCurrentElapsed();

    ScreenTimeSummary summary;
    std::vector<AppUsageEntry> all;
    all.reserve(m_todayUsage.size());

    for (const auto& [name, sec] : m_todayUsage) {
        if (sec > 0) {
            summary.totalSeconds += sec;
            all.push_back(AppUsageEntry{ name, sec });
        }
    }

    std::sort(all.begin(), all.end(), [](const AppUsageEntry& a, const AppUsageEntry& b) {
        return a.seconds > b.seconds;
    });

    if (all.size() > topN) {
        all.resize(topN);
    }
    summary.topApps = std::move(all);
    return summary;
}

void ScreenTimeService::LoadToday() {
    m_todayUsage.clear();
    if (m_filePath.empty()) {
        return;
    }
    std::ifstream ifs(std::filesystem::path(m_filePath), std::ios::binary);
    if (!ifs.is_open()) {
        return;
    }
    try {
        json j = json::parse(ifs);
        std::string key = ConfigManager::WideToUtf8(m_currentDate);
        if (j.contains(key) && j[key].is_object()) {
            for (auto it = j[key].begin(); it != j[key].end(); ++it) {
                if (it.value().is_number_unsigned()) {
                    m_todayUsage[ConfigManager::Utf8ToWide(it.key())] = it.value().get<uint64_t>();
                }
            }
        }
    } catch (...) {
    }
}

void ScreenTimeService::SaveNow() {
    if (m_filePath.empty() || m_currentDate.empty()) {
        return;
    }

    json root = json::object();
    {
        std::ifstream ifs(std::filesystem::path(m_filePath), std::ios::binary);
        if (ifs.is_open()) {
            try {
                root = json::parse(ifs);
                if (!root.is_object()) {
                    root = json::object();
                }
            } catch (...) {
                root = json::object();
            }
        }
    }

    json dayObj = json::object();
    for (const auto& [name, sec] : m_todayUsage) {
        if (sec > 0) {
            dayObj[ConfigManager::WideToUtf8(name)] = sec;
        }
    }
    root[ConfigManager::WideToUtf8(m_currentDate)] = std::move(dayObj);

    std::wstring tmp = m_filePath + L".tmp";
    {
        std::ofstream ofs(std::filesystem::path(tmp), std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return;
        }
        std::string dump = root.dump(2);
        ofs.write(dump.data(), static_cast<std::streamsize>(dump.size()));
    }
    MoveFileExW(tmp.c_str(), m_filePath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

} // namespace lg
