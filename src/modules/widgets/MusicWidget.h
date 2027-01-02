#pragma once

#include <dwrite.h>
#include <wrl/client.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "modules/widgets/WidgetBase.h"

namespace lg {

class AudioController;

class MusicWidget final : public WidgetBase {
public:
    MusicWidget();
    ~MusicWidget() override;

    void SetCycleLyricStyleHandler(std::function<void()> onCycle, std::function<std::wstring()> getStyleName) {
        m_onCycleLyricStyle = std::move(onCycle);
        m_getLyricStyleName = std::move(getStyleName);
    }

protected:
    bool OnCreateContent() override;
    void OnDestroyContent() override;
    void OnDrawContent(ID2D1DeviceContext* dc, float widthDip, float heightDip, bool useDarkInk) override;
    bool OnPointerDown(float dipX, float dipY) override;
    void OnPointerMove(float dipX, float dipY) override;
    void OnPointerLeave() override;
    void OnPointerUp(float dipX, float dipY) override;
    void OnWidgetTimer(UINT_PTR timerId) override;
    bool OnCustomMessage(UINT msg, WPARAM wParam, LPARAM lParam, LRESULT& outResult) override;
    void OnFullscreenStateChanged(bool isFullscreen) override;
    void OnAppendContextMenu(HMENU hMenu) override;
    bool OnContextMenuCommand(UINT cmd) override;

private:
    enum class TransportButton {
        None = -1,
        Prev = 0,
        PlayPause = 1,
        Next = 2
    };

    static constexpr UINT_PTR kTimerIdAnimFrame = 2001;
    static constexpr UINT_PTR kTimerIdStateSync = 2002;
    static constexpr UINT kMenuIdToggleLyrics = 42201;
    static constexpr UINT kMenuIdSwitchSource = 42202;
    static constexpr UINT kMenuIdCycleLyricStyle = 42203;
    static constexpr UINT kMenuIdUnlockSource = 42204;
    static constexpr UINT kMenuIdActivatePlayer = 42205;
    static constexpr UINT kMenuIdRefetchLyrics = 42206;

    void EnsureAnimRunning();
    void StopAnimIfIdle();
    void StepAnimations(float dt);
    void TriggerTransportAction(TransportButton btn);
    TransportButton HitTestButton(float dipX, float dipY) const;
    D2D1_RECT_F GetButtonRect(TransportButton btn) const;
    D2D1_RECT_F GetProgressHitRect() const;
    D2D1_RECT_F GetProgressBarRect() const;
    double ProgressRatioFromX(float dipX) const;

    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_titleFormat;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_artistFormat;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_timeFormat;
    Microsoft::WRL::ComPtr<IDWriteTypography> m_tabularTypography;

    TransportButton m_hoveredBtn = TransportButton::None;
    TransportButton m_pressedBtn = TransportButton::None;
    bool m_hoverProgress = false;
    bool m_seekingProgress = false;
    double m_seekRatio = 0.0;
    bool m_isFullscreen = false;

    // 60fps 丝滑交互与播放动效状态
    bool m_animActive = false;
    uint64_t m_lastTickMs = 0;
    float m_hoverAnim[3] = { 0.0f, 0.0f, 0.0f };
    float m_pressAnim[3] = { 0.0f, 0.0f, 0.0f };
    float m_barHoverAnim = 0.0f;
    float m_playMorphT = 0.0f;   // 0=播放三角, 1=暂停双杠
    float m_eqOpacity = 0.0f;    // 0=静止隐藏, 1=播放律动显示
    float m_phaseSec = 0.0f;     // 律动条与流光相位

    TransportButton m_rippleBtn = TransportButton::None;
    float m_rippleT = 1.0f;      // 0..1 扩散完成

    bool m_showLyrics = true;
    bool m_pressedCover = false;
    ULONGLONG m_lastCoverClickMs = 0;
    float m_volumeHudOpacity = 0.0f;
    float m_volumeHudHoldSec = 0.0f;
    float m_lastVolumeScalar = 0.5f;
    std::function<void()> m_onCycleLyricStyle;
    std::function<std::wstring()> m_getLyricStyleName;
};

} // namespace lg
