#include "modules/island/IslandModule.h"
#include "modules/island/IslandWindow.h"
#include "core/AppContext.h"

namespace lg {

IslandModule::IslandModule() = default;

IslandModule::~IslandModule() {
    Shutdown();
}

bool IslandModule::Init(AppContext& ctx) {
    m_ctx = &ctx;

    ctx.SetIslandTrayHandlers(
        [this]() { return IsEnabled(); },
        [this]() { SetEnabled(!IsEnabled()); });

    if (ctx.ConfigMgr().Config().islandEnabled) {
        auto win = std::make_unique<IslandWindow>();
        if (win->Create(ctx)) {
            m_window = std::move(win);
        }
    }
    return true;
}

void IslandModule::Shutdown() {
    if (m_window) {
        m_window->Destroy();
        m_window.reset();
    }
    m_ctx = nullptr;
}

bool IslandModule::IsEnabled() const {
    return m_window != nullptr && m_window->IsCreated();
}

void IslandModule::SetEnabled(bool enabled) {
    if (!m_ctx) {
        return;
    }
    m_ctx->ConfigMgr().Config().islandEnabled = enabled;
    if (enabled && !m_window) {
        auto win = std::make_unique<IslandWindow>();
        if (win->Create(*m_ctx)) {
            m_window = std::move(win);
        }
    } else if (!enabled && m_window) {
        m_window->Destroy();
        m_window.reset();
        m_ctx->TrimProcessMemory();
    }
    m_ctx->ConfigMgr().Save();
}

bool IslandModule::IsPetEnabled() const {
    return m_ctx ? m_ctx->ConfigMgr().Config().islandPetEnabled : false;
}

void IslandModule::SetPetEnabled(bool enabled) {
    if (!m_ctx) {
        return;
    }
    m_ctx->ConfigMgr().Config().islandPetEnabled = enabled;
    m_ctx->ConfigMgr().Save();
    if (m_window) {
        m_window->SetPetEnabled(enabled);
    }
}

void IslandModule::ApplyScaleFromConfig() {
    if (m_window) {
        m_window->ApplyUiScale();
    }
}

void IslandModule::ApplyEdgeFromConfig() {
    if (m_window) {
        m_window->ApplyEdgeFromConfig();
    }
}

void IslandModule::OnFullscreenChanged(bool isFullscreen) {
    if (m_window) {
        m_window->SetFullscreenHidden(isFullscreen);
    }
}

void IslandModule::OnDesktopShown() {
    if (m_window) {
        m_window->EnsureTopmostOverDesktop();
    }
}

void IslandModule::OnThemeChanged(bool isLightTheme) {
    if (m_window) {
        m_window->RefreshTheme(isLightTheme);
    }
}

void IslandModule::OnDisplayChanged() {
    if (m_window) {
        m_window->RefreshDisplayGeometry();
    }
}

void IslandModule::OnDeviceLost() {
    if (m_window) {
        m_window->OnDeviceLost();
    }
}

void IslandModule::OnDeviceRestored() {
    if (m_window) {
        m_window->OnDeviceRestored();
    }
}

bool IslandModule::OnRenderFrame(float dt) {
    if (m_window) {
        return m_window->StepAndRender(dt);
    }
    return false;
}

} // namespace lg
