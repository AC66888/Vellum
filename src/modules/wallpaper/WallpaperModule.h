#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfmediaengine.h>
#include <wrl/client.h>
#include <string>

#include "core/IModule.h"

namespace lg {

class WallpaperModule final : public IModule {
public:
    WallpaperModule();
    ~WallpaperModule() override;

    std::wstring_view Name() const override { return L"WallpaperEngine"; }
    bool Init(AppContext& ctx) override;
    void Shutdown() override;

    void OnFullscreenChanged(bool isFullscreen) override;
    void OnRunningAppsChanged() override;
    void OnDisplayChanged() override;
    void OnExplorerRestarted() override;
    void OnSessionPowerChanged(bool sessionPaused, bool onBattery) override;
    void OnDeviceLost() override;
    void OnDeviceRestored() override;
    bool OnRenderFrame(float dt) override;

    bool IsEnabled() const { return m_enabled; }
    void SetEnabled(bool enabled);
    void SetWallpaperPath(const std::wstring& path);
    void SetFitMode(int fitMode);
    void SetVolume(float volume01);
    void SetShaderMode(int shaderMode);
    void SetPauseOnBattery(bool pauseOnBattery);
    void RestoreSystemWallpaper();

private:
    class MediaEngineNotify;
    static constexpr UINT kMsgMediaEvent = WM_APP + 401;

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool StartWallpaper();
    void StopWallpaper(bool restoreDesktopRepaint);

    bool CreateHostWindow();
    bool CreateSwapChainResources();
    void ReleaseSwapChainResources();

    bool LoadStaticImage(const std::wstring& path);
    void RenderStaticImage();
    void RenderBuiltinShaderFrame();
    void PushBackBufferToGlassWallpaper();
    bool StartVideoEngine(const std::wstring& path);
    void StopVideoEngine();

    void EvaluatePauseState();
    static bool IsVideoFile(const std::wstring& path);
    static HWND FindWorkerWHost(HWND& outDefViewSibling);
    static bool IsDesktopOccludedByMaximizedWindow();
    static RECT ComputeFitRect(UINT srcW, UINT srcH, UINT dstW, UINT dstH, int fitMode);

    AppContext* m_ctx = nullptr;
    HWND m_hwnd = nullptr;
    HWND m_workerW = nullptr;
    HPOWERNOTIFY m_powerNotify = nullptr;
    bool m_wtsRegistered = false;

    Microsoft::WRL::ComPtr<IDXGISwapChain1> m_swapChain;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> m_d2dContext;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_targetBitmap;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> m_staticBitmap;

    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> m_dxgiManager;
    Microsoft::WRL::ComPtr<IMFMediaEngine> m_mediaEngine;
    Microsoft::WRL::ComPtr<MediaEngineNotify> m_notify;
    bool m_mfStarted = false;

    bool m_enabled = false;
    bool m_isVideo = false;
    bool m_videoReady = false;
    bool m_videoErrored = false;
    bool m_paused = false;
    bool m_isFullscreen = false;
    bool m_isSessionLocked = false;
    bool m_isDisplayOff = false;
    bool m_onBattery = false;
    bool m_pauseOnBattery = true;

    UINT m_widthPx = 1920;
    UINT m_heightPx = 1080;
    int m_fitMode = 0;
    int m_shaderMode = 0; // 0=本地图片/视频, 1=内置极光流光, 2=内置深海琉光
    float m_volume = 0.0f;
    float m_shaderTimeSec = 0.0f;
    ULONGLONG m_lastRenderTickMs = 0;
    ULONGLONG m_lastGlassSyncMs = 0;
    std::wstring m_path;
};

} // namespace lg
