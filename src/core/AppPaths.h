#pragma once

#include <windows.h>
#include <shlobj.h>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace lg {

class AppPaths {
public:
    static std::filesystem::path GetExecutableDir() {
        std::wstring buf(512, L'\0');
        for (;;) {
            const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
            if (len == 0) {
                return std::filesystem::current_path();
            }
            if (len < buf.size() - 1) {
                buf.resize(len);
                return std::filesystem::path(buf).parent_path();
            }
            if (buf.size() >= 32768) {
                return std::filesystem::current_path();
            }
            buf.resize(buf.size() * 2);
        }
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
        wchar_t envBuf[1024]{};
        if (GetEnvironmentVariableW(L"VELLUM_DATA_DIR", envBuf, ARRAYSIZE(envBuf)) > 0 && envBuf[0] != L'\0') {
            return false;
        }
        const auto exeDir = GetExecutableDir();
        std::error_code ec;
        const bool hasFlag = std::filesystem::exists(exeDir / L"portable.flag", ec);
        const bool hasLocalConfig = std::filesystem::exists(exeDir / L"config.json", ec);
        if (!hasFlag && !hasLocalConfig) {
            return false;
        }

        // 缓存当前进程对 exeDir 的可写探测结果，避免重复建删临时文件触发杀软实时扫描
        static std::mutex s_probeMtx;
        static std::filesystem::path s_cachedDir;
        static bool s_cachedWritable = false;
        static bool s_hasCached = false;
        std::lock_guard<std::mutex> lock(s_probeMtx);
        if (!s_hasCached || s_cachedDir != exeDir) {
            s_cachedDir = exeDir;
            s_cachedWritable = IsDirectoryWritable(exeDir);
            s_hasCached = true;
        }
        return s_cachedWritable;
    }

    static std::filesystem::path GetDataDir() {
        wchar_t envBuf[1024]{};
        const DWORD envLen = GetEnvironmentVariableW(L"VELLUM_DATA_DIR", envBuf, ARRAYSIZE(envBuf));
        if (envLen > 0 && envLen < ARRAYSIZE(envBuf) && envBuf[0] != L'\0') {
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

    static std::filesystem::path GetGlassProfilePath() {
        return GetDataDir() / L"glass_profile.json";
    }

    static std::filesystem::path GetLyricsCacheDir() {
        const auto dir = GetDataDir() / L"lyrics_cache";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return dir;
    }

    static std::filesystem::path GetWeatherCachePath() {
        return GetDataDir() / L"weather_cache.json";
    }

    static std::filesystem::path GetLaunchFreqPath() {
        return GetDataDir() / L"launch_freq.json";
    }
};

} // namespace lg
