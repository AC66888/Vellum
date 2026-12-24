#include <windows.h>
#include <objbase.h>
#include <memory>

#include "core/AppContext.h"
#include "core/ClickAuditLog.h"
#include "core/DesktopHelper.h"
#include <atomic>
#include <thread>
#include "core/GlassTunerOverlay.h"
#include "modules/control_center/ControlCenterModule.h"
#include "modules/dock/DockModule.h"
#include "modules/launcher/LauncherModule.h"
#include "modules/settings/SettingsWindow.h"
#include "modules/statusbar/StatusBarModule.h"
#include "modules/wallpaper/WallpaperModule.h"
#include "modules/widgets/WidgetManager.h"

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE /*hPrevInstance*/, PWSTR /*lpCmdLine*/, int /*nCmdShow*/) {
    // 单实例互斥锁
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Local\\LiquidGlass_SingleInstance_Mutex");
    if (!hMutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (hMutex) {
            CloseHandle(hMutex);
        }
        return 0;
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    lg::DesktopHelper::InstallTaskbarSafetyHooks();

    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(hrCom)) {
        CloseHandle(hMutex);
        return -1;
    }

    lg::ClickAuditLog::Instance().Init();
    lg::ClickAuditLog::Instance().lastHeartbeatMs.store(GetTickCount64(), std::memory_order_release);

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

            ctx.SetQuickPanelHandlers(
                [ccPtr]() { ccPtr->Toggle(); },
                [launcherPtr]() { launcherPtr->Toggle(); },
                [settingsPtr]() { settingsPtr->Toggle(); });
            ctx.SetDockEnabledHandler([dockPtr](bool en) { dockPtr->SetEnabled(en); });
            ctx.SetLauncherStateHandlers(
                [launcherPtr]() { return launcherPtr->IsOpen(); },
                [launcherPtr]() { launcherPtr->CloseAnimated(); });

            lg::GlassTunerOverlay glassTuner;
            glassTuner.Bind(&ctx, &statusBarPtr->LensEffect(), [statusBarPtr]() {
                statusBarPtr->RequestLensRedraw();
            });
            ctx.SetGlassTunerHandler([&glassTuner]() { glassTuner.Toggle(); });

            ctx.LogStartupMilestone("UI_Init_Total");

            // 后台 Watchdog 线程：每 500ms 探活主 UI 线程心跳，若卡死 >2000ms 立刻落盘卡死阶段
            std::atomic<bool> watchdogStop{ false };
            HWND hostHwnd = ctx.HostHwnd();
            std::thread watchdog([&watchdogStop, hostHwnd]() {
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
                        // 系统休眠/挂起恢复产生的大跨度时间跳变，直接重置基线，避免误报卡死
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

            // 纯事件驱动阻塞消息循环：空闲时 0% CPU 占用 + 单条消息超 150ms 精确告警
            MSG msg{};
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
            watchdogStop.store(true, std::memory_order_release);
            if (watchdog.joinable()) {
                watchdog.join();
            }
            exitCode = static_cast<int>(msg.wParam);
            ctx.Shutdown();
        }
    }

    CoUninitialize();
    CloseHandle(hMutex);
    return exitCode;
}
