#pragma once

#include <windows.h>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace lg {

struct IndexedApp {
    std::wstring name;
    std::wstring lowerName;
    std::wstring exeNameLower;
    std::wstring pinyinFull;
    std::wstring pinyinInitials;
    std::wstring launchPath; // .lnk / .exe / shell:AppsFolder\<AUMID> / vellum:cmd:<id>
    std::wstring aumid;      // UWP AppUserModelId（非 UWP 为空）
    bool isUwp = false;
    bool isCommand = false;
    int launchCount = 0;
};

class AppIndex {
public:
    AppIndex() = default;
    ~AppIndex();

    AppIndex(const AppIndex&) = delete;
    AppIndex& operator=(const AppIndex&) = delete;

    void Start();
    void Stop();

    std::vector<IndexedApp> Search(const std::wstring& query, size_t maxResults = 32) const;
    void RecordLaunch(const std::wstring& launchKey);

    // 内置四则/括号/幂/函数计算器（支持 "=128*1.5" 或 "(1920-680)/2"）
    static bool TryEvaluateExpression(const std::wstring& query, std::wstring& outResult);

private:
    void RebuildIndex();
    void ScanDirectory(const std::wstring& dirPath, bool recursive, std::vector<IndexedApp>& out);
    void ScanUwpApps(std::vector<IndexedApp>& out);
    void AppendBuiltinCommands(std::vector<IndexedApp>& out);
    void WatcherLoop();
    void LoadLaunchCounts();
    void SaveLaunchCounts() const;
    std::wstring LaunchFreqFilePath() const;

    static std::wstring ToLower(const std::wstring& s);
    static void BuildPinyin(const std::wstring& s, std::wstring& outFull, std::wstring& outInitials);
    static int ScoreMatch(const IndexedApp& app, const std::wstring& lowerQuery);

    mutable std::mutex m_mtx;
    std::vector<IndexedApp> m_apps;
    std::unordered_map<std::wstring, int> m_launchCounts;
    std::vector<std::pair<std::wstring, bool>> m_watchDirs; // (path, recursive)

    HANDLE m_stopEvent = nullptr;
    std::atomic<bool> m_stop{ false };
    std::thread m_watcher;
};

} // namespace lg
