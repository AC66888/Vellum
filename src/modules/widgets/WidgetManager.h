#pragma once

#include <memory>
#include <string>
#include "core/IModule.h"

namespace lg {

class ClockWidget;
class MusicWidget;
class LyricWidget;
class SystemMonitorWidget;
class NoteWidget;

class WidgetManager final : public IModule {
public:
    enum class WidgetId {
        Clock,
        Music,
        Lyric,
        SysMonitor,
        Note
    };

    WidgetManager();
    ~WidgetManager() override;

    std::wstring_view Name() const override { return L"Widgets"; }
    bool Init(AppContext& ctx) override;
    void Shutdown() override;

    void OnFullscreenChanged(bool isFullscreen) override;
    void OnDesktopShown() override;
    void OnThemeChanged(bool isLightTheme) override;
    void OnThemePresetChanged(const std::string& preset) override;
    void OnDisplayChanged() override;
    void OnDeviceLost() override;
    void OnDeviceRestored() override;

    bool IsWidgetEnabled(WidgetId id) const;
    void SetWidgetEnabled(WidgetId id, bool enabled);
    void ResetAllWidgetPositions();
    void RefreshLyricConfig();

private:
    void CreateClockWidget();
    void CreateMusicWidget();
    void CreateLyricWidget();
    void CreateSysMonitorWidget();
    void CreateNoteWidget();
    void AlignMusicBelowClock();
    void DestroyWidget(WidgetId id);

    AppContext* m_ctx = nullptr;
    std::unique_ptr<ClockWidget> m_clock;
    std::unique_ptr<MusicWidget> m_music;
    std::unique_ptr<LyricWidget> m_lyric;
    std::unique_ptr<SystemMonitorWidget> m_sysMonitor;
    std::unique_ptr<NoteWidget> m_note;
};

} // namespace lg
