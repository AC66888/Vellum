#pragma once

#include <memory>
#include "core/IModule.h"

namespace lg {

class IslandWindow;

class IslandModule final : public IModule {
public:
    IslandModule();
    ~IslandModule() override;

    std::wstring_view Name() const override { return L"DynamicIsland"; }
    bool Init(AppContext& ctx) override;
    void Shutdown() override;

    void OnFullscreenChanged(bool isFullscreen) override;
    void OnDesktopShown() override;
    void OnThemeChanged(bool isLightTheme) override;
    void OnDisplayChanged() override;
    void OnDeviceLost() override;
    void OnDeviceRestored() override;
    bool OnRenderFrame(float dt) override;

    bool IsEnabled() const;
    void SetEnabled(bool enabled);
    bool IsPetEnabled() const;
    void SetPetEnabled(bool enabled);
    void ApplyScaleFromConfig();
    void ApplyEdgeFromConfig();

private:
    AppContext* m_ctx = nullptr;
    std::unique_ptr<IslandWindow> m_window;
};

} // namespace lg
