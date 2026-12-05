#pragma once

#include <memory>
#include "core/IModule.h"

namespace lg {

class ClockWidget;
class MusicWidget;

class WidgetManager final : public IModule {
public:
    enum class WidgetId {
        Clock,
        Music
    };

    WidgetManager();
    ~WidgetManager() override;

    std::wstring_view Name() const override { return L"Widgets"; }
    bool Init(AppContext& ctx) override;
    void Shutdown() override;

    void OnFullscreenChanged(bool isFullscreen) override;
    void OnDesktopShown() override;
    void OnThemeChanged(bool isLightTheme) override;
    void OnDisplayChanged() override;
    void OnDeviceLost() override;
    void OnDeviceRestored() override;

    bool IsWidgetEnabled(WidgetId id) const;
    void SetWidgetEnabled(WidgetId id, bool enabled);

private:
    void CreateClockWidget();
    void CreateMusicWidget();
    void DestroyWidget(WidgetId id);

    AppContext* m_ctx = nullptr;
    std::unique_ptr<ClockWidget> m_clock;
    std::unique_ptr<MusicWidget> m_music;
};

} // namespace lg
