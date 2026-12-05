#include "modules/island/NotesStore.h"
#include "core/ConfigManager.h"

#include <windows.h>
#include <nlohmann/json.hpp>
#include <filesystem>
#include <fstream>

namespace lg {

using json = nlohmann::json;

bool NotesStore::Load() {
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::filesystem::path dir = std::filesystem::path(exePath).parent_path();
    m_filePath = (dir / L"notes.json").wstring();

    std::ifstream ifs(std::filesystem::path(m_filePath), std::ios::binary);
    if (!ifs.is_open()) {
        return true;
    }

    try {
        json j = json::parse(ifs);
        m_items.clear();
        if (j.contains("notes") && j["notes"].is_array()) {
            for (const auto& entry : j["notes"]) {
                NoteItem item;
                item.text = ConfigManager::Utf8ToWide(entry.value("text", ""));
                item.done = entry.value("done", false);
                if (!item.text.empty()) {
                    m_items.push_back(std::move(item));
                }
                if (m_items.size() >= kMaxNotes) {
                    break;
                }
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool NotesStore::Save() const {
    if (m_filePath.empty()) {
        return false;
    }

    json j;
    json arr = json::array();
    for (const auto& item : m_items) {
        arr.push_back({
            { "text", ConfigManager::WideToUtf8(item.text) },
            { "done", item.done }
        });
    }
    j["notes"] = std::move(arr);

    std::wstring tmp = m_filePath + L".tmp";
    {
        std::ofstream ofs(std::filesystem::path(tmp), std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        std::string dump = j.dump(2);
        ofs.write(dump.data(), static_cast<std::streamsize>(dump.size()));
        if (!ofs.good()) {
            return false;
        }
    }
    return MoveFileExW(tmp.c_str(), m_filePath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

bool NotesStore::AddNote(const std::wstring& text) {
    auto first = text.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) {
        return false;
    }
    auto last = text.find_last_not_of(L" \t\r\n");
    std::wstring trimmed = text.substr(first, last - first + 1);
    if (trimmed.empty()) {
        return false;
    }

    m_items.insert(m_items.begin(), NoteItem{ std::move(trimmed), false });
    if (m_items.size() > kMaxNotes) {
        m_items.resize(kMaxNotes);
    }
    Save();
    return true;
}

bool NotesStore::ToggleDone(size_t index) {
    if (index >= m_items.size()) {
        return false;
    }
    m_items[index].done = !m_items[index].done;
    Save();
    return true;
}

bool NotesStore::DeleteNote(size_t index) {
    if (index >= m_items.size()) {
        return false;
    }
    m_items.erase(m_items.begin() + static_cast<std::ptrdiff_t>(index));
    Save();
    return true;
}

} // namespace lg
