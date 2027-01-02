#include <windows.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "core/AppPaths.h"
#include "core/ClickAuditLog.h"
#include "core/ConfigManager.h"
#include "core/HotkeyUtils.h"
#include "core/IconCache.h"
#include "core/LrcParser.h"
#include "core/ThemePalette.h"
#include "core/WorkerPool.h"
#include "modules/launcher/AppIndex.h"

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

    // 1. 写入包含废弃旧字段及负坐标多屏小组件的 JSON，验证向后兼容与 v1.2.0 字段持久化
    {
        std::ofstream ofs(cfgPath, std::ios::binary | std::ios::trunc);
        ofs << R"({
            "schemaVersion": 2,
            "dockEnabled": false,
            "statusBarEnabled": true,
            "islandEnabled": true,
            "aiAccounts": [{"id":"x","name":"y"}],
            "mailAccounts": [],
            "themePreset": "deep_teal",
            "unifiedBarMode": false,
            "reserveBarWorkArea": false,
            "hideSecondaryTaskbars": true,
            "statusBarAutoHide": 2,
            "statusBarShowMetrics": true,
            "enableNcmCdpSync": true,
            "lyricsWhitelistBrowsers": true,
            "lyricsShowTranslation": false,
            "lyricsOffsetMs": -350,
            "lyricMode": 1,
            "lyricMood": 3,
            "hotkeyLauncher": "ctrl+space",
            "hotkeyDock": "alt+d",
            "hotkeyGlassTuner": "off",
            "hotkeyControlCenter": "ctrl+alt+c",
            "hotkeySettings": "ctrl+alt+s",
            "hotkeyLyricsToggle": "ctrl+alt+l",
            "hotkeyLyricsOffsetMinus": "ctrl+alt+minus",
            "hotkeyLyricsOffsetPlus": "ctrl+alt+plus",
            "dockOpacity": 99.0,
            "maxScale": 1.85,
            "dock_pinned_apps": [
                {"name":"Notepad","path":"C:\\Windows\\System32\\notepad.exe","args":"","iconPath":"","iconIndex":0}
            ],
            "clockShowSeconds": false,
            "clockUse12Hour": true,
            "musicShowLyrics": false,
            "noteText": "测试便签内容",
            "widgets": {
                "clock": {"enabled": true, "locked": true, "hasSavedPos": true, "x": -1280, "y": -140, "scale": 1.25, "opacity": 0.85},
                "sysMonitor": {"enabled": true, "locked": false, "hasSavedPos": true, "x": -400, "y": 80, "scale": 1.0, "opacity": 0.9},
                "note": {"enabled": true, "locked": false, "hasSavedPos": false}
            },
            "wallpaper": {
                "enabled": true,
                "path": "",
                "fitMode": 1,
                "volume": 0.4,
                "pauseOnBattery": false,
                "shaderMode": 2
            }
        })";
    }

    lg::ConfigManager mgr;
    VELLUM_EXPECT(mgr.LoadFromPath(cfgPath.wstring()), "LoadFromPath should succeed on legacy+v2 json");
    const auto& c = mgr.Config();
    VELLUM_EXPECT(c.schemaVersion == 2, "schemaVersion should be 2");
    VELLUM_EXPECT(!c.dockEnabled, "dockEnabled should be false");
    VELLUM_EXPECT(c.themePreset == "deep_teal", "themePreset should be deep_teal");
    VELLUM_EXPECT(!c.unifiedBarMode, "unifiedBarMode should be false");
    VELLUM_EXPECT(!c.reserveBarWorkArea, "reserveBarWorkArea should be false");
    VELLUM_EXPECT(c.hideSecondaryTaskbars, "hideSecondaryTaskbars should be true");
    VELLUM_EXPECT(c.statusBarAutoHide == 2, "statusBarAutoHide should be 2");
    VELLUM_EXPECT(c.statusBarShowMetrics, "statusBarShowMetrics should be true");
    VELLUM_EXPECT(c.enableNcmCdpSync, "enableNcmCdpSync should be true");
    VELLUM_EXPECT(c.lyricsWhitelistBrowsers, "lyricsWhitelistBrowsers should be true");
    VELLUM_EXPECT(!c.lyricsShowTranslation, "lyricsShowTranslation should be false");
    VELLUM_EXPECT(c.lyricsOffsetMs == -350, "lyricsOffsetMs should be -350");
    VELLUM_EXPECT(c.lyricMode == 1 && c.lyricMood == 3, "lyricMode/lyricMood should match");
    VELLUM_EXPECT(c.hotkeyLauncher == "ctrl+space", "hotkeyLauncher should match");
    VELLUM_EXPECT(c.hotkeyDock == "alt+d", "hotkeyDock should match");
    VELLUM_EXPECT(c.hotkeyGlassTuner == "off", "hotkeyGlassTuner should match");
    VELLUM_EXPECT(c.hotkeyControlCenter == "ctrl+alt+c", "hotkeyControlCenter should match");
    VELLUM_EXPECT(c.dockOpacity <= 1.0f && c.dockOpacity >= 0.35f, "dockOpacity should clamp");
    VELLUM_EXPECT(std::fabs(c.maxScale - 1.85f) < 0.01f, "maxScale up to 2.0 should be preserved");
    VELLUM_EXPECT(c.clockWidget.hasSavedPos && c.clockWidget.x == -1280 && c.clockWidget.y == -140,
                  "negative multi-monitor widget coordinates must round-trip");
    VELLUM_EXPECT(std::fabs(c.clockWidget.scale - 1.25f) < 0.01f && std::fabs(c.clockWidget.opacity - 0.85f) < 0.01f,
                  "widget scale/opacity must round-trip");
    VELLUM_EXPECT(c.sysMonitorWidget.enabled && c.sysMonitorWidget.x == -400, "sysMonitorWidget must load");
    VELLUM_EXPECT(c.noteWidget.enabled && !c.noteWidget.hasSavedPos, "noteWidget must load");
    VELLUM_EXPECT(!c.clockShowSeconds && c.clockUse12Hour && !c.musicShowLyrics, "clock/music flags must load");
    VELLUM_EXPECT(c.noteText == L"测试便签内容", "noteText UTF-8 round-trip must match");
    VELLUM_EXPECT(c.wallpaper.shaderMode == 2 && !c.wallpaper.pauseOnBattery, "wallpaper shaderMode & pauseOnBattery must load");

    // 2. 保存后再读回，确认不含已废弃字段且新字段完整落盘
    VELLUM_EXPECT(mgr.Save(), "ConfigManager::Save should succeed");
    {
        std::ifstream ifs(cfgPath, std::ios::binary);
        const std::string saved((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        VELLUM_EXPECT(saved.find("islandEnabled") == std::string::npos, "deprecated islandEnabled must be stripped");
        VELLUM_EXPECT(saved.find("aiAccounts") == std::string::npos, "deprecated aiAccounts must be stripped");
        VELLUM_EXPECT(saved.find("schemaVersion") != std::string::npos, "schemaVersion must be persisted");
        VELLUM_EXPECT(saved.find("sysMonitor") != std::string::npos, "sysMonitor widget must be persisted");
        VELLUM_EXPECT(saved.find("shaderMode") != std::string::npos, "shaderMode must be persisted");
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

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void TestConfigFieldFaultToleranceAndTransactionalImport() {
    const auto dir = MakeTempTestDir(L"cfg_tx");
    const auto cfgPath = dir / L"config.json";
    const auto importGood = dir / L"good_preset.json";
    const auto importBad = dir / L"bad_preset.json";

    // 单字段类型异常时，其余合法字段不得被整文件丢弃
    {
        std::ofstream ofs(cfgPath, std::ios::binary | std::ios::trunc);
        ofs << R"({
            "themePreset": "sand",
            "dockOpacity": "not_a_number",
            "bottomMargin": 22,
            "lyricsOffsetMs": 400
        })";
    }
    lg::ConfigManager mgr;
    VELLUM_EXPECT(mgr.LoadFromPath(cfgPath.wstring()), "single bad-typed field must not fail entire config load");
    VELLUM_EXPECT(mgr.Config().themePreset == "sand", "valid themePreset must be kept despite sibling type error");
    VELLUM_EXPECT(mgr.Config().bottomMargin == 22, "valid bottomMargin must be kept");
    VELLUM_EXPECT(mgr.Config().lyricsOffsetMs == 400, "valid lyricsOffsetMs must be kept");

    // 事务性导入：损坏 JSON 必须拒绝并保留原配置
    {
        std::ofstream ofs(importBad, std::ios::binary | std::ios::trunc);
        ofs << "{ invalid json ";
    }
    VELLUM_EXPECT(!mgr.ImportFromFile(importBad.wstring()), "ImportFromFile must reject corrupt json");
    VELLUM_EXPECT(mgr.Config().themePreset == "sand", "failed import must preserve previous in-memory config");

    // 事务性导入：合法文件成功导入并保留 .bak 备份
    {
        std::ofstream ofs(importGood, std::ios::binary | std::ios::trunc);
        ofs << R"({"themePreset": "obsidian", "bottomMargin": 18})";
    }
    VELLUM_EXPECT(mgr.ImportFromFile(importGood.wstring()), "ImportFromFile must succeed on valid json");
    VELLUM_EXPECT(mgr.Config().themePreset == "obsidian", "imported themePreset must take effect");
    VELLUM_EXPECT(mgr.Config().bottomMargin == 18, "imported bottomMargin must take effect");
    VELLUM_EXPECT(std::filesystem::exists(dir / L"config.json.bak"), "successful import must create .bak backup");

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void TestAppIndexCalculator() {
    std::wstring out;
    VELLUM_EXPECT(lg::AppIndex::TryEvaluateExpression(L"=128*1.5", out) && out == L"192", "128*1.5 == 192");
    VELLUM_EXPECT(lg::AppIndex::TryEvaluateExpression(L"(1920-680)/2", out) && out == L"620", "(1920-680)/2 == 620");
    VELLUM_EXPECT(lg::AppIndex::TryEvaluateExpression(L"2^10", out) && out == L"1024", "2^10 == 1024");
    VELLUM_EXPECT(lg::AppIndex::TryEvaluateExpression(L"sqrt(144)+8", out) && out == L"20", "sqrt(144)+8 == 20");
    VELLUM_EXPECT(!lg::AppIndex::TryEvaluateExpression(L"=10/0", out), "division by zero must be rejected");
    VELLUM_EXPECT(!lg::AppIndex::TryEvaluateExpression(L"notepad", out), "plain app query must not trigger calculator");
    VELLUM_EXPECT(!lg::AppIndex::TryEvaluateExpression(L"2026", out), "bare integer without operator must not trigger calculator");
}

void TestIconCacheKeyIsolation() {
    const std::wstring k32 = lg::IconCache::MakeCacheKey(L"C:\\Windows\\System32\\Notepad.exe", L"", 0, 32);
    const std::wstring k64 = lg::IconCache::MakeCacheKey(L"c:\\windows\\system32\\notepad.exe", L"", 0, 64);
    const std::wstring k64Same = lg::IconCache::MakeCacheKey(L"C:\\WINDOWS\\SYSTEM32\\NOTEPAD.EXE", L"", 0, 64);
    const std::wstring k96 = lg::IconCache::MakeCacheKey(L"C:\\Windows\\System32\\notepad.exe", L"", 0, 96);

    VELLUM_EXPECT(k32 != k64 && k64 != k96, "IconCache keys must isolate different targetSize buckets");
    VELLUM_EXPECT(k64 == k64Same, "IconCache keys must be case-insensitive for same targetSize");
}

void TestHotkeySpecParsingAndFormatting() {
    UINT mods = 0;
    UINT vk = 0;
    VELLUM_EXPECT(lg::ParseHotkeySpec("alt+space", mods, vk) &&
                      mods == (MOD_ALT | MOD_NOREPEAT) && vk == VK_SPACE,
                  "alt+space must parse cleanly");
    VELLUM_EXPECT(lg::ParseHotkeySpec("ctrl+shift+g", mods, vk) &&
                      mods == (MOD_CONTROL | MOD_SHIFT | MOD_NOREPEAT) && vk == 'G',
                  "ctrl+shift+g must parse cleanly");
    VELLUM_EXPECT(lg::ParseHotkeySpec("win+insert", mods, vk) &&
                      mods == (MOD_WIN | MOD_NOREPEAT) && vk == VK_INSERT,
                  "win+insert must parse cleanly");
    VELLUM_EXPECT(lg::ParseHotkeySpec("ctrl+alt+f5", mods, vk) &&
                      mods == (MOD_CONTROL | MOD_ALT | MOD_NOREPEAT) && vk == VK_F5,
                  "ctrl+alt+f5 must parse cleanly");
    VELLUM_EXPECT(lg::ParseHotkeySpec("ctrl+plus", mods, vk) && vk == VK_OEM_PLUS,
                  "ctrl+plus must map to VK_OEM_PLUS");
    VELLUM_EXPECT(!lg::ParseHotkeySpec("off", mods, vk), "off must disable hotkey");
    VELLUM_EXPECT(!lg::ParseHotkeySpec("a", mods, vk), "bare key without modifier must be rejected");

    VELLUM_EXPECT(lg::FormatHotkeyLabel("ctrl+shift+g") == L"Ctrl+Shift+G", "FormatHotkeyLabel ctrl+shift+g");
    VELLUM_EXPECT(lg::FormatHotkeyLabel("win+insert") == L"Win+Ins", "FormatHotkeyLabel win+insert");
    VELLUM_EXPECT(lg::FormatHotkeyLabel("off").empty(), "FormatHotkeyLabel off must be empty");
}

void TestLrcParserAndBilingualMerge() {
    const std::string lrc =
        "[offset:500]\r\n"
        "[00:10.50]<00:10.50>Hello <00:11.00>World\r\n"
        "[00:20.00][00:30.00]Chorus Line\r\n";
    auto lines = lg::ParseLrcContent(lrc);
    VELLUM_EXPECT(lines.size() == 3, "ParseLrcContent must expand multi-timestamp lines");
    VELLUM_EXPECT(std::fabs(lines[0].timeSec - 10.0) < 0.01, "[offset:500] must shift 10.50s to 10.00s");
    VELLUM_EXPECT(lines[0].text == L"Hello World", "enhanced karaoke <mm:ss.xx> tags must be stripped");
    VELLUM_EXPECT(std::fabs(lines[1].timeSec - 19.5) < 0.01 && std::fabs(lines[2].timeSec - 29.5) < 0.01,
                  "multi-timestamp chorus lines must be sorted and offset-adjusted");

    const std::string tlyric =
        "[00:10.10]你好世界\n"
        "[00:19.50]副歌句\n";
    lg::MergeLrcTranslation(lines, tlyric);
    VELLUM_EXPECT(lines[0].translation == L"你好世界", "bilingual translation within tolerance must attach");
    VELLUM_EXPECT(lines[1].translation == L"副歌句", "second line translation must attach");
    VELLUM_EXPECT(lines[2].translation.empty(), "unmatched timestamp must keep empty translation");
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
    VELLUM_EXPECT(pool.IsStopping(), "WorkerPool::IsStopping must be true after Shutdown");
    VELLUM_EXPECT(!pool.Post([]() {}), "WorkerPool::Post after Shutdown must return false");
}

void TestAppPathsOverride() {
    const auto dir = MakeTempTestDir(L"paths");
    SetEnvironmentVariableW(L"VELLUM_DATA_DIR", dir.c_str());
    VELLUM_EXPECT(lg::AppPaths::GetDataDir() == dir, "VELLUM_DATA_DIR override must be honored");
    VELLUM_EXPECT(lg::AppPaths::GetConfigPath() == (dir / L"config.json"), "ConfigPath must sit inside data dir");
    VELLUM_EXPECT(lg::AppPaths::GetLyricsCacheDir() == (dir / L"lyrics_cache"), "LyricsCacheDir must sit inside data dir");
    VELLUM_EXPECT(lg::AppPaths::GetWeatherCachePath() == (dir / L"weather_cache.json"), "WeatherCachePath must sit inside data dir");
    VELLUM_EXPECT(lg::AppPaths::GetLaunchFreqPath() == (dir / L"launch_freq.json"), "LaunchFreqPath must sit inside data dir");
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
    TestConfigFieldFaultToleranceAndTransactionalImport();
    TestAppIndexCalculator();
    TestIconCacheKeyIsolation();
    TestHotkeySpecParsingAndFormatting();
    TestLrcParserAndBilingualMerge();
    TestThemePalettes();
    TestWorkerPoolConcurrency();
    TestAppPathsOverride();
    TestAuditLogSilentByDefaultAndWriteWhenEnabled();

    if (g_failed == 0) {
        std::printf("[PASS] All Vellum v1.2.0 unit tests passed.\n");
        return 0;
    }
    std::fprintf(stderr, "[SUMMARY] %d assertion(s) failed.\n", g_failed);
    return 1;
}
