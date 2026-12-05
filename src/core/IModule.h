#pragma once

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
    virtual void OnDisplayChanged() {}
    virtual void OnDeviceLost() {}
    virtual void OnDeviceRestored() {}
    virtual bool OnRenderFrame(float /*dt*/) { return false; }
};

} // namespace lg
