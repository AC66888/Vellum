#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <wrl/client.h>
#include <functional>
#include <string>

#include "core/IModule.h"

namespace lg {

class DockModule;
class WidgetManager;
class WallpaperModule;
class StatusBarModule;

class SettingsWindow final : public IModule {
public:
    struct ModuleRefs {
        DockModule* dock = nullptr;
        WidgetManager* widgets = nullptr;
        WallpaperModule* wallpaper = nullptr;
        StatusBarModule* statusBar = nullptr;
    };

    SettingsWindow() = default;
    ~SettingsWindow() override;

    std::wstring_view Name() const override { return L"SettingsWindow"; }
    bool Init(AppContext& ctx) override;
    void Shutdown() override;

    void BindModules(ModuleRefs refs) { m_refs = refs; }
    void Toggle();
    void CloseNow();

    void OnThemeChanged(bool isLightTheme) override;
    void OnThemePresetChanged(const std::string& preset) override;
    void OnDisplayChanged() override;
    void OnDeviceLost() override;
    void OnDeviceRestored() override;

private:
    static constexpr float kWinW = 720.0f;
    static constexpr float kWinH = 560.0f;
    static constexpr float kCornerRadius = 22.0f;
    static constexpr float kSidebarW = 190.0f;
    static constexpr float kHeaderH = 54.0f;
    static constexpr float kFooterH = 38.0f;

    static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK BackdropWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool OpenWindow();
    bool CreateRenderResources();
    void ReleaseRenderResources();
    bool BindBackBuffer();
    bool CreateTextFormats();
    void ApplyBackdropAcrylic(bool isLightTheme);
    void SyncBounds();
    void RenderNow();

    void HandleClick(float dipX, float dipY);
    void HandleSliderDrag(float dipX);
    void HandleHotkeyKeyDown(UINT vk);
    void BrowseWallpaperFile();
    void ExportConfigPreset();
    void ImportConfigPreset();

    AppContext* m_ctx = nullptr;
    ModuleRefs m_refs;

    HWND m_backdropHwnd = nullptr;
    HWND m_overlayHwnd = nullptr;

    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2dContext;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_targetBitmap;
    Microsoft::WRL::ComPtr<IDCompositionTarget> m_dcompTarget;
    Microsoft::WRL::ComPtr<IDCompositionVisual2> m_dcompVisual;

    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_headerFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_secFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_labelFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_centerFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_fluentFmt;

    bool m_isOpen = false;
    bool m_isLightTheme = false;
    float m_dpiScale = 1.0f;
    int m_posX = 0;
    int m_posY = 0;
    int m_widthPx = 700;
    int m_heightPx = 560;

    int m_activeTab = 0; // 0=常规, 1=Dock, 2=桌面小组件, 3=壁纸, 4=配置备份
    float m_scrollY = 0.0f;
    float m_maxScrollY = 0.0f;

    bool m_draggingWindow = false;
    bool m_draggingScrollbar = false;
    float m_scrollDragStartY = 0.0f;
    float m_scrollDragStartVal = 0.0f;
    POINT m_dragOffset{};
    int m_draggingSlider = 0; // 1..11
    int m_recordingHotkeySlot = -1; // -1=未录制, 0..7=对应热键槽位
    D2D1_RECT_F m_draggingSliderRect{};
    float m_mouseDipX = -1.0f;
    float m_mouseDipY = -1.0f;
    std::wstring m_statusMsg;
};

} // namespace lg
