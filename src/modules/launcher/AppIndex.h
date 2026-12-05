#pragma once

#include <windows.h>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace lg {

struct IndexedApp {
    std::wstring name;
    std::wstring lowerName;
    std::wstring pinyinInitials;
    std::wstring launchPath; // .lnk 或 .exe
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

private:
    void RebuildIndex();
    void ScanDirectory(const std::wstring& dirPath, std::vector<IndexedApp>& out);
    void WatcherLoop();

    static std::wstring ToLower(const std::wstring& s);
    static std::wstring BuildPinyinInitials(const std::wstring& s);
    static int ScoreMatch(const IndexedApp& app, const std::wstring& lowerQuery);

    mutable std::mutex m_mtx;
    std::vector<IndexedApp> m_apps;
    std::vector<std::wstring> m_watchDirs;

    HANDLE m_stopEvent = nullptr;
    std::atomic<bool> m_stop{ false };
    std::thread m_watcher;
};

} // namespace lg
