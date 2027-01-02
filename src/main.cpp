#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cwchar>
#include <memory>
#include <string>
#include <thread>

#include "core/AppContext.h"
#include "core/ClickAuditLog.h"
#include "core/DesktopHelper.h"
#include "core/GlassTunerOverlay.h"
#include "core/WorkerPool.h"
#include "modules/control_center/ControlCenterModule.h"
#include "modules/dock/DockModule.h"
#include "modules/launcher/LauncherModule.h"
#include "modules/settings/SettingsWindow.h"
#include "modules/statusbar/StatusBarModule.h"
#include "modules/wallpaper/WallpaperModule.h"
#include "modules/widgets/WidgetManager.h"

namespace {

struct StartupOptions {
    bool restoreTaskbarOnly = false;
    bool debugAudit = false;
    bool debugShaderReload = false;
    bool watchdogMode = false;
    DWORD watchdogParentPid = 0;
    std::wstring watchdogEventName;
    RECT watchdogWorkArea{};
    bool hasWatchdogWorkArea = false;
};

StartupOptions ParseStartupOptions() {
    StartupOptions opt;

    wchar_t envBuf[32]{};
    if (GetEnvironmentVariableW(L"VELLUM_DEBUG_AUDIT", envBuf, ARRAYSIZE(envBuf)) > 0 &&
        wcscmp(envBuf, L"1") == 0) {
        opt.debugAudit = true;
    }

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) {
        return opt;
    }

    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--restore-taskbar") {
            opt.restoreTaskbarOnly = true;
        } else if (arg == L"--debug-audit") {
            opt.debugAudit = true;
        } else if (arg == L"--debug-shader-reload") {
            opt.debugShaderReload = true;
        } else if (arg.rfind(L"--watchdog-pid=", 0) == 0) {
            opt.watchdogMode = true;
            opt.watchdogParentPid = static_cast<DWORD>(wcstoul(arg.c_str() + 15, nullptr, 10));
        } else if (arg.rfind(L"--watchdog-event=", 0) == 0) {
            opt.watchdogEventName = arg.substr(17);
        } else if (arg.rfind(L"--workarea=", 0) == 0) {
            long l = 0, t = 0, r = 0, b = 0;
            if (swscanf_s(arg.c_str() + 11, L"%ld,%ld,%ld,%ld", &l, &t, &r, &b) == 4 && r > l && b > t) {
                opt.watchdogWorkArea = RECT{ l, t, r, b };
                opt.hasWatchdogWorkArea = true;
            }
        }
    }

    LocalFree(argv);
    return opt;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE /*hPrevInstance*/, PWSTR /*lpCmdLine*/, int /*nCmdShow*/) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    const StartupOptions opts = ParseStartupOptions();
    if (opts.restoreTaskbarOnly) {
        lg::DesktopHelper::ForceRestoreAllTaskbarsAndWorkArea();
        return 0;
    }
    if (opts.watchdogMode) {
        return lg::DesktopHelper::RunTaskbarWatchdogMode(
            opts.watchdogParentPid,
            opts.watchdogEventName,
            opts.watchdogWorkArea,
            opts.hasWatchdogWorkArea);
    }

    // 单实例互斥锁（新键 + 兼容旧 LiquidGlass 互斥锁检查）
    HANDLE hLegacyCheck = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\LiquidGlass_SingleInstance_Mutex");
    if (hLegacyCheck) {
        CloseHandle(hLegacyCheck);
        return 0;
    }
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Local\\Vellum_SingleInstance_Mutex");
    if (!hMutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (hMutex) {
            CloseHandle(hMutex);
        }
        return 0;
    }

    lg::DesktopHelper::InstallTaskbarSafetyHooks();

    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(hrCom)) {
        CloseHandle(hMutex);
        return -1;
    }

    // Release 默认关闭审计日志与 500ms 心跳轮询，仅 --debug-audit 显式开启
    lg::ClickAuditLog::Instance().Init(opts.debugAudit);
    if (opts.debugAudit) {
        lg::ClickAuditLog::Instance().lastHeartbeatMs.store(GetTickCount64(), std::memory_order_release);
    }

    int exitCode = 0;
    {
        lg::AppContext ctx;
        if (!ctx.Initialize(hInstance)) {
            exitCode = -2;
        } else {
            auto wallpaperMod = std::make_unique<lg::WallpaperModule>();
            auto* wallpaperPtr = wallpaperMod.get();
            ctx.RegisterModule(std::move(wallpaperMod));

            auto dockMod = std::make_unique<lg::DockModule>();
            auto* dockPtr = dockMod.get();
            ctx.RegisterModule(std::move(dockMod));

            auto statusBarMod = std::make_unique<lg::StatusBarModule>();
            auto* statusBarPtr = statusBarMod.get();
            if (opts.debugShaderReload) {
                statusBarPtr->LensEffect().SetAutoHotReloadEnabled(true);
            }
            ctx.RegisterModule(std::move(statusBarMod));
            ctx.SetStatusBarTrayHandlers(
                [statusBarPtr]() { return statusBarPtr->IsEnabled(); },
                [statusBarPtr]() { statusBarPtr->SetEnabled(!statusBarPtr->IsEnabled()); });

            auto widgetMod = std::make_unique<lg::WidgetManager>();
            auto* widgetPtr = widgetMod.get();
            ctx.RegisterModule(std::move(widgetMod));

            auto ccMod = std::make_unique<lg::ControlCenterModule>();
            auto* ccPtr = ccMod.get();
            ctx.RegisterModule(std::move(ccMod));

            auto launcherMod = std::make_unique<lg::LauncherModule>();
            auto* launcherPtr = launcherMod.get();
            ctx.RegisterModule(std::move(launcherMod));

            auto settingsMod = std::make_unique<lg::SettingsWindow>();
            auto* settingsPtr = settingsMod.get();
            settingsPtr->BindModules({ dockPtr, widgetPtr, wallpaperPtr, statusBarPtr });
            ctx.RegisterModule(std::move(settingsMod));

            ctx.SetDockTrayHandlers(
                [dockPtr]() { return dockPtr->IsEnabled(); },
                [dockPtr]() { dockPtr->SetEnabled(!dockPtr->IsEnabled()); });
            ctx.SetQuickPanelHandlers(
                [ccPtr]() { ccPtr->Toggle(); },
                [launcherPtr]() { launcherPtr->Toggle(); },
                [settingsPtr]() { settingsPtr->Toggle(); });
            ctx.SetDockEnabledHandler([dockPtr](bool en) { dockPtr->SetEnabled(en); });
            ctx.SetLauncherStateHandlers(
                [launcherPtr]() { return launcherPtr->IsOpen(); },
                [launcherPtr]() { launcherPtr->CloseAnimated(); });
            ctx.SetLyricsHotkeyHandlers(
                [widgetPtr]() {
                    const bool cur = widgetPtr->IsWidgetEnabled(lg::WidgetManager::WidgetId::Lyric);
                    widgetPtr->SetWidgetEnabled(lg::WidgetManager::WidgetId::Lyric, !cur);
                },
                [&ctx](int deltaMs) {
                    auto& cfg = ctx.ConfigMgr().Config();
                    cfg.lyricsOffsetMs = std::clamp(cfg.lyricsOffsetMs + deltaMs, -5000, 5000);
                    ctx.Media().SetLyricsOffsetMs(cfg.lyricsOffsetMs);
                    ctx.ConfigMgr().Save();
                });

            lg::GlassTunerOverlay glassTuner;
            glassTuner.Bind(&ctx, &statusBarPtr->LensEffect(), [statusBarPtr]() {
                statusBarPtr->RequestLensRedraw();
            });
            ctx.SetGlassTunerHandlers(
                [&glassTuner]() { glassTuner.Toggle(); },
                [&glassTuner]() { glassTuner.OnDisplayChanged(); },
                [&glassTuner]() { glassTuner.OnDeviceLost(); });

            ctx.LogStartupMilestone("UI_Init_Total");

            // 仅在 --debug-audit 模式下启动 500ms UI Watchdog；正常模式零后台轮询线程，空闲真正 0% CPU
            std::atomic<bool> watchdogStop{ false };
            std::thread watchdog;
            if (opts.debugAudit) {
                HWND hostHwnd = ctx.HostHwnd();
                watchdog = std::thread([&watchdogStop, hostHwnd]() {
                    uint64_t tick = 0;
                    while (!watchdogStop.load(std::memory_order_acquire)) {
                        Sleep(500);
                        if (watchdogStop.load(std::memory_order_acquire)) break;
                        if (hostHwnd && IsWindow(hostHwnd)) {
                            PostMessageW(hostHwnd, WM_NULL, 0, 0);
                        }
                        ++tick;
                        const ULONGLONG now = GetTickCount64();
                        const ULONGLONG last = lg::ClickAuditLog::Instance().lastHeartbeatMs.load(std::memory_order_acquire);
                        const uint64_t hb = lg::ClickAuditLog::Instance().uiHeartbeat.load(std::memory_order_acquire);
                        const ULONGLONG delta = (now > last) ? (now - last) : 0;
                        if (delta > 10000) {
                            lg::ClickAuditLog::Instance().lastHeartbeatMs.store(now, std::memory_order_release);
                        } else if (delta > 2000) {
                            lg::ClickAuditLog::Instance().Log(
                                "WATCHDOG", "UI_STALL_DETECTED stallMs=%llu hb=%llu stage=%s",
                                delta, hb, lg::ClickAuditLog::Instance().uiStage.load(std::memory_order_acquire));
                        } else if (tick <= 14 && (tick % 2 == 0)) {
                            lg::ClickAuditLog::Instance().Log(
                                "HEARTBEAT", "UI_ALIVE hb=%llu stage=%s",
                                hb, lg::ClickAuditLog::Instance().uiStage.load(std::memory_order_acquire));
                        }
                    }
                });
            }

            // 纯事件驱动阻塞消息循环：静止阻塞在 GetMessageW()，0% CPU 空转
            MSG msg{};
            if (opts.debugAudit) {
                while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                    const ULONGLONG t0 = GetTickCount64();
                    lg::ClickAuditLog::Instance().uiHeartbeat.fetch_add(1, std::memory_order_relaxed);
                    lg::ClickAuditLog::Instance().lastHeartbeatMs.store(t0, std::memory_order_release);
                    lg::ClickAuditLog::Instance().uiStage.store("dispatch", std::memory_order_relaxed);
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                    const ULONGLONG cost = GetTickCount64() - t0;
                    if (cost > 150) {
                        lg::ClickAuditLog::Instance().Log(
                            "SLOW_MSG", "hwnd=0x%p msg=0x%04X costMs=%llu",
                            static_cast<void*>(msg.hwnd), msg.message, cost);
                    }
                    lg::ClickAuditLog::Instance().uiStage.store("idle_wait", std::memory_order_relaxed);
                }
            } else {
                while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }

            watchdogStop.store(true, std::memory_order_release);
            if (watchdog.joinable()) {
                watchdog.join();
            }
            exitCode = static_cast<int>(msg.wParam);
            // 先停共享线程池（阻断在途异步隐藏任务），再由 ctx.Shutdown() 干净恢复原生任务栏
            lg::WorkerPool::Instance().Shutdown();
            ctx.Shutdown();
        }
    }

    lg::DesktopHelper::SignalCleanExitWatchdog();
    lg::ClickAuditLog::Instance().Shutdown();
    CoUninitialize();
    CloseHandle(hMutex);
    return exitCode;
}
