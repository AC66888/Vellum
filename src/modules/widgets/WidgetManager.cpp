#include "modules/widgets/WidgetManager.h"
#include "modules/widgets/ClockWidget.h"
#include "modules/widgets/MusicWidget.h"
#include "modules/widgets/LyricWidget.h"
#include "core/AppContext.h"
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
        [this]() { SetWidgetEnabled(WidgetId::Music, !IsWidgetEnabled(WidgetId::Music)); });

    const auto& cfg = ctx.ConfigMgr().Config();
    if (cfg.lyricWidget.enabled) {
        CreateLyricWidget();
    }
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
    if (m_lyric) {
        m_lyric->Destroy();
        m_lyric.reset();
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
    if (m_lyric) {
        m_lyric->SetFullscreenHidden(isFullscreen);
    }
}

void WidgetManager::OnDesktopShown() {
    if (m_clock) {
        m_clock->OnDesktopShown();
    }
    if (m_music) {
        m_music->OnDesktopShown();
    }
    if (m_lyric) {
        m_lyric->OnDesktopShown();
    }
}

void WidgetManager::OnThemeChanged(bool isLightTheme) {
    if (m_clock) {
        m_clock->RefreshTheme(isLightTheme);
    }
    if (m_music) {
        m_music->RefreshTheme(isLightTheme);
    }
    if (m_lyric) {
        m_lyric->RefreshTheme(isLightTheme);
    }
}

void WidgetManager::OnDisplayChanged() {
    if (m_clock) {
        m_clock->RefreshDisplayGeometry();
    }
    if (m_music) {
        m_music->RefreshDisplayGeometry();
    }
    if (m_lyric) {
        m_lyric->RefreshDisplayGeometry();
    }
}

void WidgetManager::OnDeviceLost() {
    if (m_clock) {
        m_clock->OnDeviceLost();
    }
    if (m_music) {
        m_music->OnDeviceLost();
    }
    if (m_lyric) {
        m_lyric->OnDeviceLost();
    }
}

void WidgetManager::OnDeviceRestored() {
    if (m_clock) {
        m_clock->OnDeviceRestored();
    }
    if (m_music) {
        m_music->OnDeviceRestored();
    }
    if (m_lyric) {
        m_lyric->OnDeviceRestored();
    }
}

bool WidgetManager::IsWidgetEnabled(WidgetId id) const {
    switch (id) {
    case WidgetId::Clock:
        return m_clock != nullptr && m_clock->IsCreated();
    case WidgetId::Music:
        return m_music != nullptr && m_music->IsCreated();
    case WidgetId::Lyric:
        return m_lyric != nullptr && m_lyric->IsCreated();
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
    } else if (id == WidgetId::Lyric) {
        cfg.lyricWidget.enabled = enabled;
        if (enabled && !m_lyric) {
            CreateLyricWidget();
        } else if (!enabled && m_lyric) {
            DestroyWidget(WidgetId::Lyric);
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
    const float dpiScale = static_cast<float>(GetDpiForSystem()) / 96.0f;
    const LONG cardWpx = static_cast<LONG>(std::lround(316.0f * dpiScale));
    const LONG marginRight = static_cast<LONG>(std::lround(24.0f * dpiScale));
    const LONG marginTop = static_cast<LONG>(std::lround(48.0f * dpiScale));
    POINT defaultPos{
        static_cast<LONG>(mi.rcWork.right - cardWpx - marginRight),
        static_cast<LONG>(mi.rcWork.top + marginTop)
    };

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
    const float dpiScale = static_cast<float>(GetDpiForSystem()) / 96.0f;
    const LONG cardWpx = static_cast<LONG>(std::lround(316.0f * dpiScale));
    const LONG marginRight = static_cast<LONG>(std::lround(24.0f * dpiScale));
    const LONG marginTop = static_cast<LONG>(std::lround((48.0f + 128.0f + 12.0f) * dpiScale));
    POINT defaultPos{
        static_cast<LONG>(mi.rcWork.right - cardWpx - marginRight),
        static_cast<LONG>(mi.rcWork.top + marginTop)
    };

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
    widget->SetCycleLyricStyleHandler(
        [this]() {
            if (m_lyric) {
                m_lyric->CycleStyle();
            }
        },
        [this]() -> std::wstring {
            return m_lyric ? m_lyric->CurrentStyleName() : L"";
        });
    if (widget->Create(*m_ctx, m_ctx->ConfigMgr().Config().musicWidget, defaultPos, std::move(cb))) {
        m_music = std::move(widget);
    }
    // 创建完成后按实际矩形强制纠正：时钟高度随天气文案变化，
    // 桌面显示的天气卡与歌曲卡必须在同一列里上下错开，不能叠在一起。
    AlignMusicBelowClock();
}

void WidgetManager::AlignMusicBelowClock() {
    if (!m_music || !m_clock || !m_music->IsCreated() || !m_clock->IsCreated()) {
        return;
    }
    const LONG gapPx = static_cast<LONG>(std::lround(12.0f * m_clock->DpiScale()));
    const int cLeft = m_clock->PosX();
    const int cRight = cLeft + m_clock->WidthPx();
    const int cBottom = m_clock->PosY() + m_clock->HeightPx();

    const int mLeft = m_music->PosX();
    const int mRight = mLeft + m_music->WidthPx();
    const int mTop = m_music->PosY();

    const bool horizontallyOverlapping = (mLeft < cRight) && (mRight > cLeft);
    if (!horizontallyOverlapping) {
        return;
    }
    // 两张卡片在同一列时，确保严格垂直对齐且保持 12 DIP 间距，并同步刷新玻璃折射 UV
    const bool usingDefaultPos = m_ctx && m_ctx->ConfigMgr().Config().musicWidget.x < 0;
    const int targetX = usingDefaultPos ? cLeft : mLeft;
    const int targetY = (mTop < cBottom + gapPx || usingDefaultPos) ? (cBottom + gapPx) : mTop;
    if (targetX != mLeft || targetY != mTop) {
        m_music->SetPositionPx(targetX, targetY);
    }
}

void WidgetManager::CreateLyricWidget() {
    if (!m_ctx || m_lyric) {
        return;
    }
    auto widget = std::make_unique<LyricWidget>();
    if (widget->Create(*m_ctx)) {
        m_lyric = std::move(widget);
    }
}

void WidgetManager::DestroyWidget(WidgetId id) {
    if (id == WidgetId::Clock && m_clock) {
        m_clock->Destroy();
        m_clock.reset();
    } else if (id == WidgetId::Music && m_music) {
        m_music->Destroy();
        m_music.reset();
    } else if (id == WidgetId::Lyric && m_lyric) {
        m_lyric->Destroy();
        m_lyric.reset();
    }
    if (m_ctx) {
        m_ctx->TrimProcessMemory();
    }
}

} // namespace lg
