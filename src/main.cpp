#include <windows.h>
#include <objbase.h>
#include <memory>

#include "core/AppContext.h"
#include "core/DesktopHelper.h"
#include "modules/control_center/ControlCenterModule.h"
#include "modules/dock/DockModule.h"
#include "modules/island/IslandModule.h"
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

            auto islandMod = std::make_unique<lg::IslandModule>();
            auto* islandPtr = islandMod.get();
            ctx.RegisterModule(std::move(islandMod));

            auto ccMod = std::make_unique<lg::ControlCenterModule>();
            auto* ccPtr = ccMod.get();
            ctx.RegisterModule(std::move(ccMod));

            auto launcherMod = std::make_unique<lg::LauncherModule>();
            auto* launcherPtr = launcherMod.get();
            ctx.RegisterModule(std::move(launcherMod));

            auto settingsMod = std::make_unique<lg::SettingsWindow>();
            auto* settingsPtr = settingsMod.get();
            settingsPtr->BindModules({ dockPtr, widgetPtr, islandPtr, wallpaperPtr, statusBarPtr });
            ctx.RegisterModule(std::move(settingsMod));

            ctx.SetQuickPanelHandlers(
                [ccPtr]() { ccPtr->Toggle(); },
                [launcherPtr]() { launcherPtr->Toggle(); },
                [settingsPtr]() { settingsPtr->Toggle(); });

            // 纯事件驱动阻塞消息循环：空闲时 0% CPU 占用
            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            exitCode = static_cast<int>(msg.wParam);
            ctx.Shutdown();
        }
    }

    CoUninitialize();
    CloseHandle(hMutex);
    return exitCode;
}
