#pragma once

#include <string>
#include <string_view>

namespace lg {

class AppContext;

class IModule {
public:
    virtual ~IModule() = default;

    virtual std::wstring_view Name() const = 0;
    virtual bool Init(AppContext& ctx) = 0;
    virtual void Shutdown() = 0;

    virtual void OnFullscreenChanged(bool /*isFullscreen*/) {}
    virtual void OnDesktopShown() {}
    virtual void OnRunningAppsChanged() {}
    virtual void OnThemeChanged(bool /*isLightTheme*/) {}
    virtual void OnThemePresetChanged(const std::string& /*preset*/) {}
    virtual void OnDisplayChanged() {}
    virtual void OnExplorerRestarted() {}
    virtual void OnSessionPowerChanged(bool /*sessionPaused*/, bool /*onBattery*/) {}
    virtual void OnDeviceLost() {}
    virtual void OnDeviceRestored() {}
    virtual bool OnRenderFrame(float /*dt*/) { return false; }
};

} // namespace lg
