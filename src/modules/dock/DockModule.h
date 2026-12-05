#pragma once

#include <windows.h>
#include <string>
#include <unordered_set>
#include <vector>

#include "core/IModule.h"
#include "modules/dock/DockWindow.h"

namespace lg {

class DockModule final : public IModule {
public:
    DockModule() = default;
    ~DockModule() override;

    std::wstring_view Name() const override { return L"Dock"; }
    bool Init(AppContext& ctx) override;
    void Shutdown() override;

    void OnFullscreenChanged(bool isFullscreen) override;
    void OnDesktopShown() override;
    void OnRunningAppsChanged() override;
    void OnThemeChanged(bool isLightTheme) override;
    void OnDisplayChanged() override;
    void OnDeviceLost() override;
    void OnDeviceRestored() override;
    bool OnRenderFrame(float dt) override;

    bool IsEnabled() const;
    void SetEnabled(bool enabled);
    void ApplyAppearanceConfig();

private:
    struct RunningUnpinnedApp {
        std::wstring name;
        std::wstring fullPath;
        std::wstring exeLower;
    };

    void RebuildItems();
    void RefreshRunningIndicators();
    void RefreshRecycleBinState();
    void ActivateApp(size_t index, bool forceNewInstance);
    void UnpinItem(size_t index);
    void PinRunningApp(size_t index);
    void MovePinnedItem(size_t index, bool moveLeft);
    void ReorderItem(size_t fromIndex, size_t toIndex);
    void AddAppViaDialog();
    void AddFolderViaDialog();
    void EmptyRecycleBin();
    void RestoreBuiltinIcons();
    void PinDroppedFiles(const std::vector<std::wstring>& paths, int insertAtPinnedIndex = -1);

    static std::wstring ExtractExeNameLower(const std::wstring& fullPath);
    static HWND FindRunningWindowForExe(const std::wstring& exeNameLower);

    AppContext* m_ctx = nullptr;
    DockWindow m_window;
    std::vector<RunningUnpinnedApp> m_runningUnpinned;
    std::unordered_set<std::wstring> m_dismissedRunningExes;
    bool m_recycleBinHasItems = false;
};

} // namespace lg
