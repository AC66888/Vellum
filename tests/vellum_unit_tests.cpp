#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "core/AppPaths.h"
#include "core/ClickAuditLog.h"
#include "core/ConfigManager.h"
#include "core/ThemePalette.h"
#include "core/WorkerPool.h"

namespace {

int g_failed = 0;

#define VELLUM_EXPECT(cond, msg)                                                      \
    do {                                                                              \
        if (!(cond)) {                                                                \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg));    \
            ++g_failed;                                                               \
        }                                                                             \
    } while (0)

std::filesystem::path MakeTempTestDir(const wchar_t* tag) {
    const auto base = std::filesystem::temp_directory_path() /
                      (std::wstring(L"vellum_test_") + tag + L"_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(base, ec);
    std::filesystem::create_directories(base, ec);
    return base;
}

void TestConfigRoundTripAndLegacyCompat() {
    const auto dir = MakeTempTestDir(L"cfg");
    const auto cfgPath = dir / L"config.json";

    // 1. 写入包含废弃旧字段（islandEnabled/aiAccounts/mailAccounts）的旧版 JSON，验证向后兼容且不报错
    {
        std::ofstream ofs(cfgPath, std::ios::binary | std::ios::trunc);
        ofs << R"({
            "dockEnabled": false,
            "statusBarEnabled": true,
            "islandEnabled": true,
            "aiAccounts": [{"id":"x","name":"y"}],
            "mailAccounts": [],
            "themePreset": "deep_teal",
            "unifiedBarMode": false,
            "reserveBarWorkArea": false,
            "hideSecondaryTaskbars": true,
            "enableNcmCdpSync": true,
            "hotkeyLauncher": "ctrl+space",
            "hotkeyDock": "alt+d",
            "hotkeyGlassTuner": "off",
            "dockOpacity": 99.0,
            "dock_pinned_apps": [
                {"name":"Notepad","path":"C:\\Windows\\System32\\notepad.exe","args":"","iconPath":"","iconIndex":0}
            ]
        })";
    }

    lg::ConfigManager mgr;
    VELLUM_EXPECT(mgr.LoadFromPath(cfgPath.wstring()), "LoadFromPath should succeed on legacy json");
    VELLUM_EXPECT(!mgr.Config().dockEnabled, "dockEnabled should be false");
    VELLUM_EXPECT(mgr.Config().themePreset == "deep_teal", "themePreset should be deep_teal");
    VELLUM_EXPECT(!mgr.Config().unifiedBarMode, "unifiedBarMode should be false");
    VELLUM_EXPECT(!mgr.Config().reserveBarWorkArea, "reserveBarWorkArea should be false");
    VELLUM_EXPECT(mgr.Config().hideSecondaryTaskbars, "hideSecondaryTaskbars should be true");
    VELLUM_EXPECT(mgr.Config().enableNcmCdpSync, "enableNcmCdpSync should be true");
    VELLUM_EXPECT(mgr.Config().hotkeyLauncher == "ctrl+space", "hotkeyLauncher should match");
    VELLUM_EXPECT(mgr.Config().hotkeyDock == "alt+d", "hotkeyDock should match");
    VELLUM_EXPECT(mgr.Config().hotkeyGlassTuner == "off", "hotkeyGlassTuner should match");
    VELLUM_EXPECT(mgr.Config().dockOpacity <= 1.0f && mgr.Config().dockOpacity >= 0.35f, "dockOpacity should clamp");

    // 2. 保存后再读回，确认不含已废弃字段且新字段完整落盘
    VELLUM_EXPECT(mgr.Save(), "ConfigManager::Save should succeed");
    {
        std::ifstream ifs(cfgPath, std::ios::binary);
        const std::string saved((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        VELLUM_EXPECT(saved.find("islandEnabled") == std::string::npos, "deprecated islandEnabled must be stripped");
        VELLUM_EXPECT(saved.find("aiAccounts") == std::string::npos, "deprecated aiAccounts must be stripped");
        VELLUM_EXPECT(saved.find("reserveBarWorkArea") != std::string::npos, "reserveBarWorkArea must be persisted");
        VELLUM_EXPECT(saved.find("hideSecondaryTaskbars") != std::string::npos, "hideSecondaryTaskbars must be persisted");
        VELLUM_EXPECT(saved.find("enableNcmCdpSync") != std::string::npos, "enableNcmCdpSync must be persisted");
    }

    // 3. 损坏 JSON 自动备份为 .invalid 并安全恢复默认值
    {
        std::ofstream ofs(cfgPath, std::ios::binary | std::ios::trunc);
        ofs << "{ broken json !!!";
    }
    lg::ConfigManager mgrCorrupt;
    VELLUM_EXPECT(!mgrCorrupt.LoadFromPath(cfgPath.wstring()), "corrupt json should report false");
    VELLUM_EXPECT(std::filesystem::exists(dir / L"config.json.invalid"), "corrupt file should be backed up as .invalid");
    VELLUM_EXPECT(mgrCorrupt.Config().reserveBarWorkArea == true, "default reserveBarWorkArea must be true");
    VELLUM_EXPECT(mgrCorrupt.Config().hideSecondaryTaskbars == false, "default hideSecondaryTaskbars must be false");
    VELLUM_EXPECT(mgrCorrupt.Config().enableNcmCdpSync == false, "default enableNcmCdpSync must be false");

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void TestThemePalettes() {
    const auto frost = lg::GetThemePalette("frost");
    const auto teal = lg::GetThemePalette("deep_teal");
    const auto obsidian = lg::GetThemePalette("obsidian");
    const auto sand = lg::GetThemePalette("sand");
    const auto clear = lg::GetThemePalette("clear");
    const auto fallback = lg::GetThemePalette("nonexistent_theme");

    VELLUM_EXPECT(frost.isLight, "frost should be light theme");
    VELLUM_EXPECT(sand.isLight, "sand should be light theme");
    VELLUM_EXPECT(!teal.isLight, "deep_teal should be dark theme");
    VELLUM_EXPECT(!obsidian.isLight, "obsidian should be dark theme");
    VELLUM_EXPECT(!clear.isLight, "clear should be dark theme");
    VELLUM_EXPECT(fallback.isLight == frost.isLight, "unknown theme should fall back to frost");
}

void TestWorkerPoolConcurrency() {
    lg::WorkerPool pool(2);
    std::atomic<int> counter{ 0 };
    constexpr int kTasks = 40;
    for (int i = 0; i < kTasks; ++i) {
        VELLUM_EXPECT(pool.Post([&counter]() {
            counter.fetch_add(1, std::memory_order_relaxed);
        }), "WorkerPool::Post should succeed");
    }
    for (int wait = 0; wait < 200 && counter.load(std::memory_order_acquire) < kTasks; ++wait) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    VELLUM_EXPECT(counter.load(std::memory_order_acquire) == kTasks, "All queued WorkerPool tasks must execute");
    VELLUM_EXPECT(pool.ThreadCount() == 2, "WorkerPool thread count must match target");
    pool.Shutdown();
    VELLUM_EXPECT(!pool.Post([]() {}), "WorkerPool::Post after Shutdown must return false");
}

void TestAppPathsOverride() {
    const auto dir = MakeTempTestDir(L"paths");
    SetEnvironmentVariableW(L"VELLUM_DATA_DIR", dir.c_str());
    VELLUM_EXPECT(lg::AppPaths::GetDataDir() == dir, "VELLUM_DATA_DIR override must be honored");
    VELLUM_EXPECT(lg::AppPaths::GetConfigPath() == (dir / L"config.json"), "ConfigPath must sit inside data dir");
    VELLUM_EXPECT(lg::AppPaths::GetLyricsCacheDir() == (dir / L"lyrics_cache"), "LyricsCacheDir must sit inside data dir");
    SetEnvironmentVariableW(L"VELLUM_DATA_DIR", nullptr);

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void TestAuditLogSilentByDefaultAndWriteWhenEnabled() {
    const auto dir = MakeTempTestDir(L"audit");
    auto& log = lg::ClickAuditLog::Instance();
    log.Shutdown();

    // 默认禁用：不得创建文件
    log.Init(false, dir.wstring());
    VELLUM_EXPECT(!log.IsEnabled(), "ClickAuditLog must be disabled when Init(false)");
    log.Log("TEST", "should_not_be_written");
    VELLUM_EXPECT(!std::filesystem::exists(dir / L"debug_click_audit.log"), "Disabled audit log must not create disk file");

    // 显式启用：落盘并关闭
    log.Init(true, dir.wstring());
    VELLUM_EXPECT(log.IsEnabled(), "ClickAuditLog must be enabled when Init(true)");
    log.Log("TEST", "hello_vellum_audit");
    log.Shutdown();
    VELLUM_EXPECT(std::filesystem::exists(dir / L"debug_click_audit.log"), "Enabled audit log must write disk file");

    std::ifstream ifs(dir / L"debug_click_audit.log", std::ios::binary);
    const std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    VELLUM_EXPECT(content.find("hello_vellum_audit") != std::string::npos, "Audit log must contain logged message");

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

} // namespace

int main() {
    TestConfigRoundTripAndLegacyCompat();
    TestThemePalettes();
    TestWorkerPoolConcurrency();
    TestAppPathsOverride();
    TestAuditLogSilentByDefaultAndWriteWhenEnabled();

    if (g_failed == 0) {
        std::printf("[PASS] All Vellum unit tests passed.\n");
        return 0;
    }
    std::fprintf(stderr, "[SUMMARY] %d assertion(s) failed.\n", g_failed);
    return 1;
}
