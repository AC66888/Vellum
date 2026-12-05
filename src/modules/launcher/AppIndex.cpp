#include "modules/launcher/AppIndex.h"

#include <shlobj.h>
#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <unordered_set>

namespace lg {

namespace {

wchar_t GetGbkPinyinInitial(wchar_t ch) {
    if (ch < 0x80) {
        return static_cast<wchar_t>(std::towlower(ch));
    }
    char gbk[4]{};
    BOOL usedDefault = FALSE;
    int len = WideCharToMultiByte(936, 0, &ch, 1, gbk, sizeof(gbk), nullptr, &usedDefault);
    if (len != 2 || usedDefault) {
        return 0;
    }
    uint16_t code = (static_cast<uint16_t>(static_cast<uint8_t>(gbk[0])) << 8) |
                    static_cast<uint16_t>(static_cast<uint8_t>(gbk[1]));

    // GB2312 一级汉字拼音首字母区间表（覆盖约 3755 个常用简体汉字）
    static constexpr uint16_t kBounds[23] = {
        0xB0A1, 0xB0C5, 0xB2C1, 0xB4EE, 0xB6EA, 0xB7A2, 0xB8C1, 0xB9FE,
        0xBBF7, 0xBFA6, 0xC0AC, 0xC2E8, 0xC4C3, 0xC5B6, 0xC5BE, 0xC6DA,
        0xC8BB, 0xC8F6, 0xCBFA, 0xCDDA, 0xCEF4, 0xD1B9, 0xD4D1
    };
    static constexpr wchar_t kLetters[23] = {
        L'a', L'b', L'c', L'd', L'e', L'f', L'g', L'h',
        L'j', L'k', L'l', L'm', L'n', L'o', L'p', L'q',
        L'r', L's', L't', L'w', L'x', L'y', L'z'
    };

    if (code < kBounds[0] || code > 0xD7F9) {
        return 0;
    }
    for (int i = 22; i >= 0; --i) {
        if (code >= kBounds[i]) {
            return kLetters[i];
        }
    }
    return 0;
}

std::wstring GetKnownFolderPath(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &raw)) && raw) {
        out = raw;
        CoTaskMemFree(raw);
    }
    return out;
}

} // namespace

AppIndex::~AppIndex() {
    Stop();
}

void AppIndex::Start() {
    Stop();
    m_watchDirs.clear();

    auto addDir = [this](REFKNOWNFOLDERID id) {
        std::wstring p = GetKnownFolderPath(id);
        if (!p.empty() && std::filesystem::exists(p)) {
            m_watchDirs.push_back(std::move(p));
        }
    };
    // 仅收录用户桌面与公共桌面项目，彻底剔除开始菜单中杂乱的系统管理工具与卸载项
    addDir(FOLDERID_Desktop);
    addDir(FOLDERID_PublicDesktop);

    RebuildIndex();

    m_stop.store(false, std::memory_order_release);
    m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (m_stopEvent && !m_watchDirs.empty()) {
        m_watcher = std::thread(&AppIndex::WatcherLoop, this);
    }
}

void AppIndex::Stop() {
    m_stop.store(true, std::memory_order_release);
    if (m_stopEvent) {
        SetEvent(m_stopEvent);
    }
    if (m_watcher.joinable()) {
        m_watcher.join();
    }
    if (m_stopEvent) {
        CloseHandle(m_stopEvent);
        m_stopEvent = nullptr;
    }
    std::lock_guard<std::mutex> lock(m_mtx);
    m_apps.clear();
}

void AppIndex::RebuildIndex() {
    std::vector<IndexedApp> list;
    for (const auto& dir : m_watchDirs) {
        ScanDirectory(dir, list);
    }

    // 去重并按名称排序
    std::unordered_set<std::wstring> seen;
    std::vector<IndexedApp> uniqueList;
    uniqueList.reserve(list.size());
    for (auto& app : list) {
        if (seen.insert(app.lowerName).second) {
            uniqueList.push_back(std::move(app));
        }
    }

    std::sort(uniqueList.begin(), uniqueList.end(), [](const IndexedApp& a, const IndexedApp& b) {
        return a.lowerName < b.lowerName;
    });

    std::lock_guard<std::mutex> lock(m_mtx);
    m_apps = std::move(uniqueList);
}

void AppIndex::ScanDirectory(const std::wstring& dirPath, std::vector<IndexedApp>& out) {
    std::error_code ec;
    std::filesystem::directory_iterator it(
        dirPath,
        std::filesystem::directory_options::skip_permission_denied,
        ec);
    std::filesystem::directory_iterator end;

    for (; it != end; it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        const auto& p = it->path();
        std::wstring fullPath = p.wstring();

        // 跳过隐藏文件与系统文件（如 desktop.ini / thumbs.db / 临时文件）
        DWORD attrs = GetFileAttributesW(fullPath.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES ||
            (attrs & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0) {
            continue;
        }

        const bool isDir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        std::wstring ext = isDir ? std::wstring{} : ToLower(p.extension().wstring());
        if (!isDir && (ext == L".ini" || ext == L".tmp" || ext == L".db")) {
            continue;
        }

        std::wstring displayName;
        if (isDir || (ext != L".lnk" && ext != L".url" && ext != L".exe")) {
            displayName = p.filename().wstring();
        } else {
            displayName = p.stem().wstring();
        }
        if (displayName.empty()) {
            continue;
        }

        std::wstring lower = ToLower(displayName);
        if (lower == L"desktop.ini" || lower == L"thumbs.db" ||
            lower.find(L"uninstall") != std::wstring::npos ||
            lower.find(L"卸载") != std::wstring::npos) {
            continue;
        }

        IndexedApp app;
        app.name = std::move(displayName);
        app.lowerName = std::move(lower);
        app.pinyinInitials = BuildPinyinInitials(app.name);
        app.launchPath = std::move(fullPath);
        out.push_back(std::move(app));
    }
}

void AppIndex::WatcherLoop() {
    struct WatchEntry {
        HANDLE hDir = INVALID_HANDLE_VALUE;
        HANDLE hEvent = nullptr;
        OVERLAPPED ov{};
        std::vector<BYTE> buf;
    };

    std::vector<WatchEntry> entries;
    entries.reserve(m_watchDirs.size());

    for (const auto& dir : m_watchDirs) {
        HANDLE hDir = CreateFileW(
            dir.c_str(),
            FILE_LIST_DIRECTORY,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
            nullptr);
        if (hDir == INVALID_HANDLE_VALUE) {
            continue;
        }
        HANDLE hEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!hEv) {
            CloseHandle(hDir);
            continue;
        }
        WatchEntry e;
        e.hDir = hDir;
        e.hEvent = hEv;
        e.ov.hEvent = hEv;
        e.buf.resize(4096);
        entries.push_back(std::move(e));
    }

    if (entries.empty()) {
        return;
    }

    auto armWatch = [](WatchEntry& e) {
        ResetEvent(e.hEvent);
        e.ov = {};
        e.ov.hEvent = e.hEvent;
        ReadDirectoryChangesW(
            e.hDir,
            e.buf.data(),
            static_cast<DWORD>(e.buf.size()),
            FALSE,
            FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME,
            nullptr,
            &e.ov,
            nullptr);
    };

    std::vector<HANDLE> waitHandles;
    waitHandles.push_back(m_stopEvent);
    for (auto& e : entries) {
        armWatch(e);
        waitHandles.push_back(e.hEvent);
    }

    while (!m_stop.load(std::memory_order_acquire)) {
        DWORD res = WaitForMultipleObjects(
            static_cast<DWORD>(waitHandles.size()),
            waitHandles.data(),
            FALSE,
            INFINITE);
        if (res == WAIT_OBJECT_0 || m_stop.load(std::memory_order_acquire)) {
            break;
        }
        if (res > WAIT_OBJECT_0 && res < WAIT_OBJECT_0 + waitHandles.size()) {
            size_t idx = static_cast<size_t>(res - WAIT_OBJECT_0 - 1);
            DWORD bytes = 0;
            GetOverlappedResult(entries[idx].hDir, &entries[idx].ov, &bytes, FALSE);
            armWatch(entries[idx]);

            // 轻量防抖，避免安装软件瞬间写入多个快捷方式触发多次重建
            if (WaitForSingleObject(m_stopEvent, 500) == WAIT_OBJECT_0) {
                break;
            }
            RebuildIndex();
        }
    }

    for (auto& e : entries) {
        CancelIo(e.hDir);
        CloseHandle(e.hEvent);
        CloseHandle(e.hDir);
    }
}

std::wstring AppIndex::ToLower(const std::wstring& s) {
    std::wstring out = s;
    std::transform(out.begin(), out.end(), out.begin(), [](wchar_t c) {
        return static_cast<wchar_t>(std::towlower(c));
    });
    return out;
}

std::wstring AppIndex::BuildPinyinInitials(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t c : s) {
        wchar_t init = GetGbkPinyinInitial(c);
        if (init != 0 && std::iswalnum(init)) {
            out.push_back(init);
        }
    }
    return out;
}

int AppIndex::ScoreMatch(const IndexedApp& app, const std::wstring& lowerQuery) {
    if (lowerQuery.empty()) {
        return 1;
    }

    // 1. 名称前缀完全匹配
    if (app.lowerName.starts_with(lowerQuery)) {
        return 1000 - static_cast<int>(app.lowerName.size());
    }
    // 2. 名称连续子串匹配
    size_t subPos = app.lowerName.find(lowerQuery);
    if (subPos != std::wstring::npos) {
        return 750 - static_cast<int>(subPos * 4);
    }
    // 3. 拼音首字母前缀/子串匹配
    if (app.pinyinInitials.starts_with(lowerQuery)) {
        return 680 - static_cast<int>(app.pinyinInitials.size());
    }
    size_t pyPos = app.pinyinInitials.find(lowerQuery);
    if (pyPos != std::wstring::npos) {
        return 520 - static_cast<int>(pyPos * 4);
    }

    // 4. 英文/拼音模糊子序列匹配
    auto subseqMatch = [](const std::wstring& haystack, const std::wstring& needle) -> bool {
        size_t j = 0;
        for (size_t i = 0; i < haystack.size() && j < needle.size(); ++i) {
            if (haystack[i] == needle[j]) {
                ++j;
            }
        }
        return j == needle.size();
    };

    if (subseqMatch(app.lowerName, lowerQuery)) {
        return 300 - static_cast<int>(app.lowerName.size());
    }
    if (subseqMatch(app.pinyinInitials, lowerQuery)) {
        return 220 - static_cast<int>(app.pinyinInitials.size());
    }

    return 0;
}

std::vector<IndexedApp> AppIndex::Search(const std::wstring& query, size_t maxResults) const {
    std::wstring lowerQ = ToLower(query);
    std::vector<std::pair<int, IndexedApp>> scored;

    {
        std::lock_guard<std::mutex> lock(m_mtx);
        scored.reserve(std::min(m_apps.size(), size_t{ 64 }));
        for (const auto& app : m_apps) {
            int sc = ScoreMatch(app, lowerQ);
            if (sc > 0) {
                scored.emplace_back(sc, app);
            }
        }
    }

    if (!lowerQ.empty()) {
        std::stable_sort(scored.begin(), scored.end(), [](const auto& a, const auto& b) {
            return a.first > b.first;
        });
    }

    std::vector<IndexedApp> results;
    size_t count = std::min(scored.size(), maxResults);
    results.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        results.push_back(std::move(scored[i].second));
    }
    return results;
}

} // namespace lg
