#include "modules/island/ClipboardStore.h"
#include "core/ConfigManager.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

namespace lg {

using json = nlohmann::json;

bool ClipboardStore::Load() {
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::filesystem::path dir = std::filesystem::path(exePath).parent_path();
    m_filePath = (dir / L"clipboard.json").wstring();

    std::ifstream ifs(std::filesystem::path(m_filePath), std::ios::binary);
    if (!ifs.is_open()) {
        return true;
    }

    try {
        json j = json::parse(ifs);
        m_paused = j.value("paused", false);
        m_items.clear();
        if (j.contains("items") && j["items"].is_array()) {
            for (const auto& entry : j["items"]) {
                if (entry.is_string()) {
                    std::wstring w = ConfigManager::Utf8ToWide(entry.get<std::string>());
                    if (!w.empty()) {
                        m_items.push_back(std::move(w));
                    }
                    if (m_items.size() >= kMaxItems) {
                        break;
                    }
                }
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool ClipboardStore::Save() const {
    if (m_filePath.empty()) {
        return false;
    }
    // 异步后台落盘，绝不阻塞 UI 主线程（消除截图/复制瞬间磁盘 WriteThrough 卡顿）
    std::wstring filePathCopy = m_filePath;
    bool pausedCopy = m_paused;
    std::vector<std::wstring> itemsCopy = m_items;
    std::thread([filePath = std::move(filePathCopy), paused = pausedCopy, items = std::move(itemsCopy)]() {
        static std::mutex s_saveMtx;
        std::lock_guard<std::mutex> lk(s_saveMtx);
        json j;
        j["paused"] = paused;
        json arr = json::array();
        for (const auto& item : items) {
            arr.push_back(ConfigManager::WideToUtf8(item));
        }
        j["items"] = std::move(arr);

        std::wstring tmp = filePath + L".tmp";
        {
            std::ofstream ofs(std::filesystem::path(tmp), std::ios::binary | std::ios::trunc);
            if (!ofs.is_open()) return;
            std::string dump = j.dump(2);
            ofs.write(dump.data(), static_cast<std::streamsize>(dump.size()));
            if (!ofs.good()) return;
        }
        MoveFileExW(tmp.c_str(), filePath.c_str(), MOVEFILE_REPLACE_EXISTING);
    }).detach();
    return true;
}

bool ClipboardStore::AttachListener(HWND hwnd) {
    if (!hwnd || m_listening) {
        return m_listening;
    }
    m_listening = AddClipboardFormatListener(hwnd) != FALSE;
    return m_listening;
}

void ClipboardStore::DetachListener(HWND hwnd) {
    if (hwnd && m_listening) {
        RemoveClipboardFormatListener(hwnd);
        m_listening = false;
    }
}

bool ClipboardStore::ShouldIgnoreUpdate() {
    if (m_ignoreNextUpdate) {
        m_ignoreNextUpdate = false;
        return true;
    }
    return m_paused;
}

bool ClipboardStore::AddTextItemAsync(std::wstring text) {
    if (m_paused || text.empty()) {
        return false;
    }
    auto first = text.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) {
        return false;
    }
    auto last = text.find_last_not_of(L" \t\r\n");
    text = text.substr(first, last - first + 1);

    auto it = std::find(m_items.begin(), m_items.end(), text);
    if (it != m_items.end()) {
        if (it == m_items.begin()) {
            return false;
        }
        m_items.erase(it);
    }
    m_items.insert(m_items.begin(), std::move(text));
    if (m_items.size() > kMaxItems) {
        m_items.resize(kMaxItems);
    }
    Save();
    return true;
}

bool ClipboardStore::OnClipboardUpdate() {
    if (m_ignoreNextUpdate) {
        m_ignoreNextUpdate = false;
        return false;
    }
    if (m_paused) {
        return false;
    }
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        return false;
    }
    if (!OpenClipboard(nullptr)) {
        return false;
    }

    std::wstring text;
    HANDLE hData = GetClipboardData(CF_UNICODETEXT);
    if (hData) {
        const wchar_t* ptr = static_cast<const wchar_t*>(GlobalLock(hData));
        if (ptr) {
            // 限制单条最长 4096 字符防超大文本占内存
            size_t len = wcsnlen(ptr, 4096);
            text.assign(ptr, len);
            GlobalUnlock(hData);
        }
    }
    CloseClipboard();

    // 去除首尾空白
    auto first = text.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) {
        return false;
    }
    auto last = text.find_last_not_of(L" \t\r\n");
    text = text.substr(first, last - first + 1);

    // 去重并置顶
    auto it = std::find(m_items.begin(), m_items.end(), text);
    if (it != m_items.end()) {
        if (it == m_items.begin()) {
            return false;
        }
        m_items.erase(it);
    }

    m_items.insert(m_items.begin(), std::move(text));
    if (m_items.size() > kMaxItems) {
        m_items.resize(kMaxItems);
    }

    Save();
    return true;
}

bool ClipboardStore::CopyItemToSystem(size_t index) {
    if (index >= m_items.size()) {
        return false;
    }

    const std::wstring& text = m_items[index];
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!hMem) {
        return false;
    }

    void* dst = GlobalLock(hMem);
    if (!dst) {
        GlobalFree(hMem);
        return false;
    }
    std::memcpy(dst, text.c_str(), bytes);
    GlobalUnlock(hMem);

    if (!OpenClipboard(nullptr)) {
        GlobalFree(hMem);
        return false;
    }

    m_ignoreNextUpdate = true;
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, hMem)) {
        m_ignoreNextUpdate = false;
        GlobalFree(hMem);
        CloseClipboard();
        return false;
    }
    CloseClipboard();
    return true;
}

bool ClipboardStore::DeleteItem(size_t index) {
    if (index >= m_items.size()) {
        return false;
    }
    m_items.erase(m_items.begin() + static_cast<std::ptrdiff_t>(index));
    Save();
    return true;
}

void ClipboardStore::ClearAll() {
    m_items.clear();
    Save();
}

} // namespace lg
