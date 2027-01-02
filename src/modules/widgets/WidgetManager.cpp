#include "modules/widgets/WidgetManager.h"
#include "modules/widgets/ClockWidget.h"
#include "modules/widgets/MusicWidget.h"
#include "modules/widgets/LyricWidget.h"
#include "modules/widgets/SystemMonitorWidget.h"
#include "modules/widgets/NoteWidget.h"
#include "core/AppContext.h"
#include <algorithm>
#include <cmath>

namespace lg {

WidgetManager::WidgetManager() = default;

WidgetManager::~WidgetManager() {
    Shutdown();
}

bool WidgetManager::Init(AppContext& ctx) {
    m_ctx = &ctx;

    ctx.SetWidgetTrayHandlers(
        [this]() { return IsWidgetEnabled(WidgetId::Clock); },
        [this]() { return IsWidgetEnabled(WidgetId::Music); },
        [this]() { SetWidgetEnabled(WidgetId::Clock, !IsWidgetEnabled(WidgetId::Clock)); },
        [this]() { SetWidgetEnabled(WidgetId::Music, !IsWidgetEnabled(WidgetId::Music)); },
        [this]() { return IsWidgetEnabled(WidgetId::Lyric); },
        [this]() { SetWidgetEnabled(WidgetId::Lyric, !IsWidgetEnabled(WidgetId::Lyric)); },
        [this]() { return IsWidgetEnabled(WidgetId::SysMonitor); },
        [this]() { SetWidgetEnabled(WidgetId::SysMonitor, !IsWidgetEnabled(WidgetId::SysMonitor)); },
        [this]() { return IsWidgetEnabled(WidgetId::Note); },
        [this]() { SetWidgetEnabled(WidgetId::Note, !IsWidgetEnabled(WidgetId::Note)); });

    ctx.SetLyricsHotkeyHandlers(
        [this]() { SetWidgetEnabled(WidgetId::Lyric, !IsWidgetEnabled(WidgetId::Lyric)); },
        [this](int deltaMs) {
            if (!m_ctx) return;
            auto& cfg = m_ctx->ConfigMgr().Config();
            cfg.lyricsOffsetMs = std::clamp(cfg.lyricsOffsetMs + deltaMs, -5000, 5000);
            m_ctx->Media().SetLyricsOffsetMs(cfg.lyricsOffsetMs);
            m_ctx->ConfigMgr().Save();
        });

    const auto& cfg = ctx.ConfigMgr().Config();
    if (cfg.lyricWidget.enabled)      CreateLyricWidget();
    if (cfg.clockWidget.enabled)      CreateClockWidget();
    if (cfg.musicWidget.enabled)      CreateMusicWidget();
    if (cfg.sysMonitorWidget.enabled) CreateSysMonitorWidget();
    if (cfg.noteWidget.enabled)       CreateNoteWidget();
    return true;
}

void WidgetManager::Shutdown() {
    if (m_clock)      { m_clock->Destroy();      m_clock.reset(); }
    if (m_music)      { m_music->Destroy();      m_music.reset(); }
    if (m_lyric)      { m_lyric->Destroy();      m_lyric.reset(); }
    if (m_sysMonitor) { m_sysMonitor->Destroy(); m_sysMonitor.reset(); }
    if (m_note)       { m_note->Destroy();       m_note.reset(); }
    m_ctx = nullptr;
}

void WidgetManager::OnFullscreenChanged(bool isFullscreen) {
    if (m_clock)      m_clock->SetFullscreenHidden(isFullscreen);
    if (m_music)      m_music->SetFullscreenHidden(isFullscreen);
    if (m_lyric)      m_lyric->SetFullscreenHidden(isFullscreen);
    if (m_sysMonitor) m_sysMonitor->SetFullscreenHidden(isFullscreen);
    if (m_note)       m_note->SetFullscreenHidden(isFullscreen);
}

void WidgetManager::OnDesktopShown() {
    if (m_clock)      m_clock->OnDesktopShown();
    if (m_music)      m_music->OnDesktopShown();
    if (m_lyric)      m_lyric->OnDesktopShown();
    if (m_sysMonitor) m_sysMonitor->OnDesktopShown();
    if (m_note)       m_note->OnDesktopShown();
}

void WidgetManager::OnThemeChanged(bool isLightTheme) {
    if (m_clock)      m_clock->RefreshTheme(isLightTheme);
    if (m_music)      m_music->RefreshTheme(isLightTheme);
    if (m_lyric)      m_lyric->RefreshTheme(isLightTheme);
    if (m_sysMonitor) m_sysMonitor->RefreshTheme(isLightTheme);
    if (m_note)       m_note->RefreshTheme(isLightTheme);
}

void WidgetManager::OnThemePresetChanged(const std::string&) {
    if (!m_ctx) return;
    OnThemeChanged(m_ctx->CurrentThemePalette().isLight);
}

void WidgetManager::OnDisplayChanged() {
    if (m_clock)      m_clock->RefreshDisplayGeometry();
    if (m_music)      m_music->RefreshDisplayGeometry();
    if (m_lyric)      m_lyric->RefreshDisplayGeometry();
    if (m_sysMonitor) m_sysMonitor->RefreshDisplayGeometry();
    if (m_note)       m_note->RefreshDisplayGeometry();
}

void WidgetManager::OnDeviceLost() {
    if (m_clock)      m_clock->OnDeviceLost();
    if (m_music)      m_music->OnDeviceLost();
    if (m_lyric)      m_lyric->OnDeviceLost();
    if (m_sysMonitor) m_sysMonitor->OnDeviceLost();
    if (m_note)       m_note->OnDeviceLost();
}

void WidgetManager::OnDeviceRestored() {
    if (m_clock)      m_clock->OnDeviceRestored();
    if (m_music)      m_music->OnDeviceRestored();
    if (m_lyric)      m_lyric->OnDeviceRestored();
    if (m_sysMonitor) m_sysMonitor->OnDeviceRestored();
    if (m_note)       m_note->OnDeviceRestored();
}

bool WidgetManager::IsWidgetEnabled(WidgetId id) const {
    switch (id) {
    case WidgetId::Clock:      return m_clock && m_clock->IsCreated();
    case WidgetId::Music:      return m_music && m_music->IsCreated();
    case WidgetId::Lyric:      return m_lyric && m_lyric->IsCreated();
    case WidgetId::SysMonitor: return m_sysMonitor && m_sysMonitor->IsCreated();
    case WidgetId::Note:       return m_note && m_note->IsCreated();
    default:                   return false;
    }
}

void WidgetManager::SetWidgetEnabled(WidgetId id, bool enabled) {
    if (!m_ctx) return;
    auto& cfg = m_ctx->ConfigMgr().Config();
    if (id == WidgetId::Clock) {
        cfg.clockWidget.enabled = enabled;
        if (enabled && !m_clock) CreateClockWidget();
        else if (!enabled && m_clock) DestroyWidget(WidgetId::Clock);
    } else if (id == WidgetId::Music) {
        cfg.musicWidget.enabled = enabled;
        if (enabled && !m_music) CreateMusicWidget();
        else if (!enabled && m_music) DestroyWidget(WidgetId::Music);
    } else if (id == WidgetId::Lyric) {
        cfg.lyricWidget.enabled = enabled;
        if (enabled && !m_lyric) CreateLyricWidget();
        else if (!enabled && m_lyric) DestroyWidget(WidgetId::Lyric);
    } else if (id == WidgetId::SysMonitor) {
        cfg.sysMonitorWidget.enabled = enabled;
        if (enabled && !m_sysMonitor) CreateSysMonitorWidget();
        else if (!enabled && m_sysMonitor) DestroyWidget(WidgetId::SysMonitor);
    } else if (id == WidgetId::Note) {
        cfg.noteWidget.enabled = enabled;
        if (enabled && !m_note) CreateNoteWidget();
        else if (!enabled && m_note) DestroyWidget(WidgetId::Note);
    }
    m_ctx->ConfigMgr().Save();
}

void WidgetManager::RefreshLyricConfig() {
    if (m_lyric && m_lyric->IsCreated()) {
        m_lyric->RefreshConfig();
    }
}

void WidgetManager::ResetAllWidgetPositions() {
    if (!m_ctx) return;
    auto& cfg = m_ctx->ConfigMgr().Config();
    auto resetCfg = [](WidgetConfig& w) {
        w.x = -1;
        w.y = -1;
        w.hasSavedPos = false;
        w.locked = false;
        w.scale = 1.0f;
        w.opacity = 1.0f;
    };
    resetCfg(cfg.clockWidget);
    resetCfg(cfg.musicWidget);
    resetCfg(cfg.sysMonitorWidget);
    resetCfg(cfg.noteWidget);
    m_ctx->ConfigMgr().Save();

    const bool hadClock = IsWidgetEnabled(WidgetId::Clock);
    const bool hadMusic = IsWidgetEnabled(WidgetId::Music);
    const bool hadSys   = IsWidgetEnabled(WidgetId::SysMonitor);
    const bool hadNote  = IsWidgetEnabled(WidgetId::Note);

    if (hadClock) { DestroyWidget(WidgetId::Clock); CreateClockWidget(); }
    if (hadMusic) { DestroyWidget(WidgetId::Music); CreateMusicWidget(); }
    if (hadSys)   { DestroyWidget(WidgetId::SysMonitor); CreateSysMonitorWidget(); }
    if (hadNote)  { DestroyWidget(WidgetId::Note); CreateNoteWidget(); }
}

namespace {
POINT ComputeRightColumnDefaultPos(float topOffsetDip) {
    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);
    const float dpiScale = static_cast<float>(GetDpiForSystem()) / 96.0f;
    const LONG cardWpx = static_cast<LONG>(std::lround(316.0f * dpiScale));
    const LONG marginRight = static_cast<LONG>(std::lround(24.0f * dpiScale));
    const LONG marginTop = static_cast<LONG>(std::lround(topOffsetDip * dpiScale));
    return POINT{
        static_cast<LONG>(mi.rcWork.right - cardWpx - marginRight),
        static_cast<LONG>(mi.rcWork.top + marginTop)
    };
}
} // namespace

void WidgetManager::CreateClockWidget() {
    if (!m_ctx || m_clock) return;
    WidgetBase::HostCallbacks cb;
    cb.onPositionChanged = [this](int x, int y) {
        if (m_ctx) {
            auto& w = m_ctx->ConfigMgr().Config().clockWidget;
            w.x = x; w.y = y; w.hasSavedPos = true;
            m_ctx->ConfigMgr().Save();
        }
    };
    cb.onLockedChanged = [this](bool locked) {
        if (m_ctx) { m_ctx->ConfigMgr().Config().clockWidget.locked = locked; m_ctx->ConfigMgr().Save(); }
    };
    cb.onRequestHide = [this]() { SetWidgetEnabled(WidgetId::Clock, false); };

    auto widget = std::make_unique<ClockWidget>();
    if (widget->Create(*m_ctx, m_ctx->ConfigMgr().Config().clockWidget, ComputeRightColumnDefaultPos(48.0f), std::move(cb))) {
        m_clock = std::move(widget);
    }
}

void WidgetManager::CreateMusicWidget() {
    if (!m_ctx || m_music) return;
    WidgetBase::HostCallbacks cb;
    cb.onPositionChanged = [this](int x, int y) {
        if (m_ctx) {
            auto& w = m_ctx->ConfigMgr().Config().musicWidget;
            w.x = x; w.y = y; w.hasSavedPos = true;
            m_ctx->ConfigMgr().Save();
        }
    };
    cb.onLockedChanged = [this](bool locked) {
        if (m_ctx) { m_ctx->ConfigMgr().Config().musicWidget.locked = locked; m_ctx->ConfigMgr().Save(); }
    };
    cb.onRequestHide = [this]() { SetWidgetEnabled(WidgetId::Music, false); };

    auto widget = std::make_unique<MusicWidget>();
    widget->SetCycleLyricStyleHandler(
        [this]() { if (m_lyric) m_lyric->CycleStyle(); },
        [this]() -> std::wstring { return m_lyric ? m_lyric->CurrentStyleName() : L""; });
    if (widget->Create(*m_ctx, m_ctx->ConfigMgr().Config().musicWidget, ComputeRightColumnDefaultPos(48.0f + 128.0f + 12.0f), std::move(cb))) {
        m_music = std::move(widget);
    }
    AlignMusicBelowClock();
}

void WidgetManager::CreateSysMonitorWidget() {
    if (!m_ctx || m_sysMonitor) return;
    WidgetBase::HostCallbacks cb;
    cb.onPositionChanged = [this](int x, int y) {
        if (m_ctx) {
            auto& w = m_ctx->ConfigMgr().Config().sysMonitorWidget;
            w.x = x; w.y = y; w.hasSavedPos = true;
            m_ctx->ConfigMgr().Save();
        }
    };
    cb.onLockedChanged = [this](bool locked) {
        if (m_ctx) { m_ctx->ConfigMgr().Config().sysMonitorWidget.locked = locked; m_ctx->ConfigMgr().Save(); }
    };
    cb.onRequestHide = [this]() { SetWidgetEnabled(WidgetId::SysMonitor, false); };

    auto widget = std::make_unique<SystemMonitorWidget>();
    if (widget->Create(*m_ctx, m_ctx->ConfigMgr().Config().sysMonitorWidget, ComputeRightColumnDefaultPos(48.0f + 128.0f + 12.0f + 116.0f + 12.0f), std::move(cb))) {
        m_sysMonitor = std::move(widget);
    }
}

void WidgetManager::CreateNoteWidget() {
    if (!m_ctx || m_note) return;
    WidgetBase::HostCallbacks cb;
    cb.onPositionChanged = [this](int x, int y) {
        if (m_ctx) {
            auto& w = m_ctx->ConfigMgr().Config().noteWidget;
            w.x = x; w.y = y; w.hasSavedPos = true;
            m_ctx->ConfigMgr().Save();
        }
    };
    cb.onLockedChanged = [this](bool locked) {
        if (m_ctx) { m_ctx->ConfigMgr().Config().noteWidget.locked = locked; m_ctx->ConfigMgr().Save(); }
    };
    cb.onRequestHide = [this]() { SetWidgetEnabled(WidgetId::Note, false); };

    auto widget = std::make_unique<NoteWidget>();
    if (widget->Create(*m_ctx, m_ctx->ConfigMgr().Config().noteWidget, ComputeRightColumnDefaultPos(48.0f + 128.0f + 12.0f + 116.0f + 12.0f + 128.0f + 12.0f), std::move(cb))) {
        m_note = std::move(widget);
    }
}

void WidgetManager::AlignMusicBelowClock() {
    if (!m_music || !m_clock || !m_music->IsCreated() || !m_clock->IsCreated()) return;
    const LONG gapPx = static_cast<LONG>(std::lround(12.0f * m_clock->DpiScale()));
    const int cLeft = m_clock->PosX();
    const int cRight = cLeft + m_clock->WidthPx();
    const int cBottom = m_clock->PosY() + m_clock->HeightPx();

    const int mLeft = m_music->PosX();
    const int mRight = mLeft + m_music->WidthPx();
    const int mTop = m_music->PosY();

    if (!(mLeft < cRight && mRight > cLeft)) return;
    const bool usingDefaultPos = m_ctx && !m_ctx->ConfigMgr().Config().musicWidget.hasSavedPos;
    const int targetX = usingDefaultPos ? cLeft : mLeft;
    const int targetY = (mTop < cBottom + gapPx || usingDefaultPos) ? (cBottom + gapPx) : mTop;
    if (targetX != mLeft || targetY != mTop) {
        m_music->SetPositionPx(targetX, targetY);
    }
}

void WidgetManager::CreateLyricWidget() {
    if (!m_ctx || m_lyric) return;
    auto widget = std::make_unique<LyricWidget>();
    if (widget->Create(*m_ctx)) {
        m_lyric = std::move(widget);
    }
}

void WidgetManager::DestroyWidget(WidgetId id) {
    if (id == WidgetId::Clock && m_clock)           { m_clock->Destroy(); m_clock.reset(); }
    else if (id == WidgetId::Music && m_music)      { m_music->Destroy(); m_music.reset(); }
    else if (id == WidgetId::Lyric && m_lyric)      { m_lyric->Destroy(); m_lyric.reset(); }
    else if (id == WidgetId::SysMonitor && m_sysMonitor) { m_sysMonitor->Destroy(); m_sysMonitor.reset(); }
    else if (id == WidgetId::Note && m_note)        { m_note->Destroy(); m_note.reset(); }
    if (m_ctx) m_ctx->TrimProcessMemory();
}

} // namespace lg
