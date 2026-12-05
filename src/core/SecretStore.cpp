#include "core/SecretStore.h"
#include "core/ConfigManager.h"

#include <windows.h>
#include <wincrypt.h>
#include <nlohmann/json.hpp>
#include <filesystem>
#include <fstream>
#include <vector>

namespace lg {

using json = nlohmann::json;

bool SecretStore::Load() {
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::filesystem::path dir = std::filesystem::path(exePath).parent_path();
    m_filePath = (dir / L"secrets.dat").wstring();
    m_secrets.clear();

    std::ifstream ifs(std::filesystem::path(m_filePath), std::ios::binary);
    if (!ifs.is_open()) {
        return true;
    }

    std::vector<BYTE> cipher((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (cipher.empty()) {
        return true;
    }

    DATA_BLOB inBlob{};
    inBlob.pbData = cipher.data();
    inBlob.cbData = static_cast<DWORD>(cipher.size());

    DATA_BLOB outBlob{};
    if (!CryptUnprotectData(&inBlob, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outBlob)) {
        return false;
    }

    std::string plain(reinterpret_cast<const char*>(outBlob.pbData), outBlob.cbData);
    SecureZeroMemory(outBlob.pbData, outBlob.cbData);
    LocalFree(outBlob.pbData);

    try {
        json j = json::parse(plain);
        if (j.is_object()) {
            for (auto it = j.begin(); it != j.end(); ++it) {
                if (it.value().is_string()) {
                    m_secrets[ConfigManager::Utf8ToWide(it.key())] =
                        ConfigManager::Utf8ToWide(it.value().get<std::string>());
                }
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool SecretStore::Save() const {
    if (m_filePath.empty()) {
        return false;
    }

    if (m_secrets.empty()) {
        DeleteFileW(m_filePath.c_str());
        return true;
    }

    json j = json::object();
    for (const auto& [k, v] : m_secrets) {
        j[ConfigManager::WideToUtf8(k)] = ConfigManager::WideToUtf8(v);
    }
    std::string plain = j.dump();

    DATA_BLOB inBlob{};
    inBlob.pbData = reinterpret_cast<BYTE*>(plain.data());
    inBlob.cbData = static_cast<DWORD>(plain.size());

    DATA_BLOB outBlob{};
    BOOL ok = CryptProtectData(
        &inBlob,
        L"LiquidGlassSecrets",
        nullptr,
        nullptr,
        nullptr,
        CRYPTPROTECT_UI_FORBIDDEN,
        &outBlob);

    SecureZeroMemory(plain.data(), plain.size());
    if (!ok) {
        return false;
    }

    std::wstring tmp = m_filePath + L".tmp";
    bool written = false;
    {
        std::ofstream ofs(std::filesystem::path(tmp), std::ios::binary | std::ios::trunc);
        if (ofs.is_open()) {
            ofs.write(reinterpret_cast<const char*>(outBlob.pbData), static_cast<std::streamsize>(outBlob.cbData));
            written = ofs.good();
        }
    }
    LocalFree(outBlob.pbData);

    if (!written) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return MoveFileExW(tmp.c_str(), m_filePath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

void SecretStore::SetSecret(const std::wstring& id, const std::wstring& plaintext) {
    if (id.empty()) {
        return;
    }
    if (plaintext.empty()) {
        m_secrets.erase(id);
    } else {
        m_secrets[id] = plaintext;
    }
    Save();
}

std::wstring SecretStore::GetSecret(const std::wstring& id) const {
    auto it = m_secrets.find(id);
    return (it != m_secrets.end()) ? it->second : std::wstring{};
}

void SecretStore::RemoveSecret(const std::wstring& id) {
    if (m_secrets.erase(id) > 0) {
        Save();
    }
}

} // namespace lg
