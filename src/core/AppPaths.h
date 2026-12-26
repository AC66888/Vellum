#pragma once

#include <windows.h>
#include <shlobj.h>
#include <filesystem>
#include <fstream>
#include <string>

namespace lg {

class AppPaths {
public:
    static std::filesystem::path GetExecutableDir() {
        wchar_t exePath[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) {
            return std::filesystem::current_path();
        }
        return std::filesystem::path(exePath).parent_path();
    }

    static bool IsDirectoryWritable(const std::filesystem::path& dir) {
        std::error_code ec;
        if (!std::filesystem::exists(dir, ec)) {
            return false;
        }
        const auto probe = dir / (L".vellum_write_probe_" + std::to_wstring(GetCurrentProcessId()) + L".tmp");
        HANDLE h = CreateFileW(
            probe.c_str(),
            GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return false;
        }
        CloseHandle(h);
        return true;
    }

    static bool IsPortableMode() {
        wchar_t envBuf[MAX_PATH]{};
        if (GetEnvironmentVariableW(L"VELLUM_DATA_DIR", envBuf, MAX_PATH) > 0 && envBuf[0] != L'\0') {
            return false;
        }
        const auto exeDir = GetExecutableDir();
        std::error_code ec;
        const bool hasFlag = std::filesystem::exists(exeDir / L"portable.flag", ec);
        const bool hasLocalConfig = std::filesystem::exists(exeDir / L"config.json", ec);
        if (!hasFlag && !hasLocalConfig) {
            return false;
        }
        return IsDirectoryWritable(exeDir);
    }

    static std::filesystem::path GetDataDir() {
        wchar_t envBuf[MAX_PATH]{};
        const DWORD envLen = GetEnvironmentVariableW(L"VELLUM_DATA_DIR", envBuf, MAX_PATH);
        if (envLen > 0 && envLen < MAX_PATH && envBuf[0] != L'\0') {
            std::filesystem::path dir(envBuf);
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            return dir;
        }

        if (IsPortableMode()) {
            return GetExecutableDir();
        }

        PWSTR localApp = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localApp)) && localApp) {
            std::filesystem::path dir = std::filesystem::path(localApp) / L"Vellum";
            CoTaskMemFree(localApp);
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            return dir;
        }

        return GetExecutableDir();
    }

    static std::filesystem::path GetLogDir() {
        if (IsPortableMode()) {
            return GetExecutableDir();
        }
        const auto dir = GetDataDir() / L"logs";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return dir;
    }

    static std::filesystem::path GetConfigPath() {
        return GetDataDir() / L"config.json";
    }

    static std::filesystem::path GetLyricsCacheDir() {
        const auto dir = GetDataDir() / L"lyrics_cache";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return dir;
    }
};

} // namespace lg
