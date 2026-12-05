#include "modules/island/HydrationStore.h"
#include "core/ConfigManager.h"

#include <windows.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>

namespace lg {

using json = nlohmann::json;

std::wstring HydrationStore::TodayDateKey() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[16]{};
    swprintf_s(buf, L"%04u-%02u-%02u", st.wYear, st.wMonth, st.wDay);
    return buf;
}

bool HydrationStore::Load() {
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::filesystem::path dir = std::filesystem::path(exePath).parent_path();
    m_filePath = (dir / L"hydration.json").wstring();
    m_dateKey = TodayDateKey();
    m_currentMl = 0;

    std::ifstream ifs(std::filesystem::path(m_filePath), std::ios::binary);
    if (!ifs.is_open()) {
        return true;
    }

    try {
        json j = json::parse(ifs);
        std::string key = ConfigManager::WideToUtf8(m_dateKey);
        if (j.contains("history") && j["history"].is_object() && j["history"].contains(key)) {
            m_currentMl = std::clamp(j["history"][key].get<int>(), 0, 6000);
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool HydrationStore::Save() const {
    if (m_filePath.empty() || m_dateKey.empty()) {
        return false;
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

    if (!root.contains("history") || !root["history"].is_object()) {
        root["history"] = json::object();
    }
    root["goalMl"] = kDailyGoalMl;
    root["history"][ConfigManager::WideToUtf8(m_dateKey)] = m_currentMl;

    std::wstring tmp = m_filePath + L".tmp";
    {
        std::ofstream ofs(std::filesystem::path(tmp), std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        std::string dump = root.dump(2);
        ofs.write(dump.data(), static_cast<std::streamsize>(dump.size()));
    }
    return MoveFileExW(tmp.c_str(), m_filePath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

void HydrationStore::EnsureToday() {
    std::wstring today = TodayDateKey();
    if (today != m_dateKey) {
        Save();
        m_dateKey = std::move(today);
        m_currentMl = 0;
        Save();
    }
}

void HydrationStore::AddSip() {
    EnsureToday();
    m_currentMl = std::clamp(m_currentMl + kSipMl, 0, 6000);
    Save();
}

void HydrationStore::UndoSip() {
    EnsureToday();
    m_currentMl = std::clamp(m_currentMl - kSipMl, 0, 6000);
    Save();
}

} // namespace lg
