#include "modules/widgets/WidgetManager.h"
#include "modules/widgets/ClockWidget.h"
#include "modules/widgets/MusicWidget.h"
#include "core/AppContext.h"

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
        [this]() { SetWidgetEnabled(WidgetId::Music, !IsWidgetEnabled(WidgetId::Music)); });

    const auto& cfg = ctx.ConfigMgr().Config();
    if (cfg.clockWidget.enabled) {
        CreateClockWidget();
    }
    if (cfg.musicWidget.enabled) {
        CreateMusicWidget();
    }
    return true;
}

void WidgetManager::Shutdown() {
    if (m_clock) {
        m_clock->Destroy();
        m_clock.reset();
    }
    if (m_music) {
        m_music->Destroy();
        m_music.reset();
    }
    m_ctx = nullptr;
}

void WidgetManager::OnFullscreenChanged(bool isFullscreen) {
    if (m_clock) {
        m_clock->SetFullscreenHidden(isFullscreen);
    }
    if (m_music) {
        m_music->SetFullscreenHidden(isFullscreen);
    }
}

void WidgetManager::OnDesktopShown() {
    if (m_clock) {
        m_clock->OnDesktopShown();
    }
    if (m_music) {
        m_music->OnDesktopShown();
    }
}

void WidgetManager::OnThemeChanged(bool isLightTheme) {
    if (m_clock) {
        m_clock->RefreshTheme(isLightTheme);
    }
    if (m_music) {
        m_music->RefreshTheme(isLightTheme);
    }
}

void WidgetManager::OnDisplayChanged() {
    if (m_clock) {
        m_clock->RefreshDisplayGeometry();
    }
    if (m_music) {
        m_music->RefreshDisplayGeometry();
    }
}

void WidgetManager::OnDeviceLost() {
    if (m_clock) {
        m_clock->OnDeviceLost();
    }
    if (m_music) {
        m_music->OnDeviceLost();
    }
}

void WidgetManager::OnDeviceRestored() {
    if (m_clock) {
        m_clock->OnDeviceRestored();
    }
    if (m_music) {
        m_music->OnDeviceRestored();
    }
}

bool WidgetManager::IsWidgetEnabled(WidgetId id) const {
    switch (id) {
    case WidgetId::Clock:
        return m_clock != nullptr && m_clock->IsCreated();
    case WidgetId::Music:
        return m_music != nullptr && m_music->IsCreated();
    default:
        return false;
    }
}

void WidgetManager::SetWidgetEnabled(WidgetId id, bool enabled) {
    if (!m_ctx) {
        return;
    }
    auto& cfg = m_ctx->ConfigMgr().Config();
    if (id == WidgetId::Clock) {
        cfg.clockWidget.enabled = enabled;
        if (enabled && !m_clock) {
            CreateClockWidget();
        } else if (!enabled && m_clock) {
            DestroyWidget(WidgetId::Clock);
        }
    } else if (id == WidgetId::Music) {
        cfg.musicWidget.enabled = enabled;
        if (enabled && !m_music) {
            CreateMusicWidget();
        } else if (!enabled && m_music) {
            DestroyWidget(WidgetId::Music);
        }
    }
    m_ctx->ConfigMgr().Save();
}

void WidgetManager::CreateClockWidget() {
    if (!m_ctx || m_clock) {
        return;
    }

    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);
    POINT defaultPos{ static_cast<LONG>(mi.rcWork.right - 340), static_cast<LONG>(mi.rcWork.top + 28) };

    WidgetBase::HostCallbacks cb;
    cb.onPositionChanged = [this](int x, int y) {
        if (m_ctx) {
            m_ctx->ConfigMgr().Config().clockWidget.x = x;
            m_ctx->ConfigMgr().Config().clockWidget.y = y;
            m_ctx->ConfigMgr().Save();
        }
    };
    cb.onLockedChanged = [this](bool locked) {
        if (m_ctx) {
            m_ctx->ConfigMgr().Config().clockWidget.locked = locked;
            m_ctx->ConfigMgr().Save();
        }
    };
    cb.onRequestHide = [this]() {
        SetWidgetEnabled(WidgetId::Clock, false);
    };

    auto widget = std::make_unique<ClockWidget>();
    if (widget->Create(*m_ctx, m_ctx->ConfigMgr().Config().clockWidget, defaultPos, std::move(cb))) {
        m_clock = std::move(widget);
    }
}

void WidgetManager::CreateMusicWidget() {
    if (!m_ctx || m_music) {
        return;
    }

    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);
    POINT defaultPos{ static_cast<LONG>(mi.rcWork.right - 350), static_cast<LONG>(mi.rcWork.top + 170) };

    WidgetBase::HostCallbacks cb;
    cb.onPositionChanged = [this](int x, int y) {
        if (m_ctx) {
            m_ctx->ConfigMgr().Config().musicWidget.x = x;
            m_ctx->ConfigMgr().Config().musicWidget.y = y;
            m_ctx->ConfigMgr().Save();
        }
    };
    cb.onLockedChanged = [this](bool locked) {
        if (m_ctx) {
            m_ctx->ConfigMgr().Config().musicWidget.locked = locked;
            m_ctx->ConfigMgr().Save();
        }
    };
    cb.onRequestHide = [this]() {
        SetWidgetEnabled(WidgetId::Music, false);
    };

    auto widget = std::make_unique<MusicWidget>();
    if (widget->Create(*m_ctx, m_ctx->ConfigMgr().Config().musicWidget, defaultPos, std::move(cb))) {
        m_music = std::move(widget);
    }
}

void WidgetManager::DestroyWidget(WidgetId id) {
    if (id == WidgetId::Clock && m_clock) {
        m_clock->Destroy();
        m_clock.reset();
    } else if (id == WidgetId::Music && m_music) {
        m_music->Destroy();
        m_music.reset();
    }
    if (m_ctx) {
        m_ctx->TrimProcessMemory();
    }
}

} // namespace lg
