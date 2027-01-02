#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <wrl/client.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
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
    void OnThemePresetChanged(const std::string& preset) override;
    void OnDisplayChanged() override;
    void OnDeviceLost() override;
    void OnDeviceRestored() override;
    bool OnRenderFrame(float dt) override;

    bool IsEnabled() const;
    void SetEnabled(bool enabled);
    void ApplyAppearanceConfig(bool saveConfig = true);
    void RebuildItems();

private:
    struct RunningUnpinnedApp {
        std::wstring groupKey;
        std::wstring name;
        std::wstring fullPath;
        std::wstring exeLower;
        std::wstring relaunchIcon;
        HWND sampleHwnd = nullptr;
        bool isDedicatedPwa = false;
    };

    void RefreshRunningIndicators();
    void ApplyPendingRunningIndicators();
    void RefreshRecycleBinState();
    void ActivateApp(size_t index, bool forceNewInstance);
    void UnpinItem(size_t index);
    void PinRunningApp(size_t index);
    void MovePinnedItem(size_t index, bool moveLeft);
    void ReorderItem(size_t fromIndex, size_t toIndex);
    void CommitItemOrder();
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
    std::unordered_map<std::wstring, Microsoft::WRL::ComPtr<ID2D1Bitmap1>> m_pwaIconCache;
    struct RunScanShared {
        std::mutex mtx;
        std::unordered_map<std::wstring, int> windowCounts;
        bool explorerRunning = false;
        std::atomic<bool> ready{ false };
        std::atomic<bool> inFlight{ false };
        std::atomic<bool> alive{ true };
    };
    std::shared_ptr<RunScanShared> m_runScan = std::make_shared<RunScanShared>();
    struct RecycleShared {
        std::atomic<bool> inFlight{ false };
        std::atomic<int> pendingState{ -1 };
        std::atomic<bool> alive{ true };
    };
    std::shared_ptr<RecycleShared> m_rbShared = std::make_shared<RecycleShared>();
    bool m_recycleBinHasItems = false;
};

} // namespace lg
