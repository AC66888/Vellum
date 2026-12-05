#pragma once

#include <string>
#include <unordered_map>

namespace lg {

// Windows 原生 DPAPI (CryptProtectData / CryptUnprotectData) 加密保险箱
// 绑定当前 Windows 用户凭据，所有 API Key / Token / 邮箱授权码加密落盘至独立 secrets.dat，绝不明文写入 config.json
class SecretStore {
public:
    bool Load();
    bool Save() const;

    void SetSecret(const std::wstring& id, const std::wstring& plaintext);
    std::wstring GetSecret(const std::wstring& id) const;
    void RemoveSecret(const std::wstring& id);

private:
    std::wstring m_filePath;
    std::unordered_map<std::wstring, std::wstring> m_secrets;
};

} // namespace lg
