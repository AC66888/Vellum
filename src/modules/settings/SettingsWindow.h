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
class IslandModule;
class WallpaperModule;
class StatusBarModule;

class SettingsWindow final : public IModule {
public:
    struct ModuleRefs {
        DockModule* dock = nullptr;
        WidgetManager* widgets = nullptr;
        IslandModule* island = nullptr;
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
    void OnDeviceLost() override;
    void OnDeviceRestored() override;

private:
    static constexpr float kWinW = 560.0f;
    static constexpr float kWinH = 642.0f;
    static constexpr float kCornerRadius = 22.0f;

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
    void BrowseWallpaperFile();
    void ExportConfigPreset();
    void ImportConfigPreset();
    void ShowAddAiAccountDialog();
    void ShowAddMailAccountDialog();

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

    bool m_isOpen = false;
    bool m_isLightTheme = false;
    float m_dpiScale = 1.0f;
    int m_posX = 0;
    int m_posY = 0;
    int m_widthPx = 560;
    int m_heightPx = 548;

    bool m_draggingWindow = false;
    POINT m_dragOffset{};
    int m_draggingSlider = 0; // 1=opacity, 2=radius, 3=iconSize, 4=maxScale
    float m_mouseDipX = -1.0f;
    float m_mouseDipY = -1.0f;
    std::wstring m_statusMsg;
};

} // namespace lg
