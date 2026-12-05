#pragma once

#include <dwrite.h>
#include <wrl/client.h>

#include "modules/widgets/WidgetBase.h"

namespace lg {

class MusicWidget final : public WidgetBase {
public:
    MusicWidget();
    ~MusicWidget() override;

protected:
    bool OnCreateContent() override;
    void OnDestroyContent() override;
    void OnDrawContent(ID2D1DeviceContext* dc, float widthDip, float heightDip, bool isLightTheme) override;
    bool OnPointerDown(float dipX, float dipY) override;
    void OnPointerMove(float dipX, float dipY) override;
    void OnPointerLeave() override;
    void OnPointerUp(float dipX, float dipY) override;

private:
    enum class TransportButton {
        None = -1,
        Prev = 0,
        PlayPause = 1,
        Next = 2
    };

    void TriggerTransportAction(TransportButton btn);
    TransportButton HitTestButton(float dipX, float dipY) const;
    D2D1_RECT_F GetButtonRect(TransportButton btn) const;

    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_titleFormat;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_artistFormat;

    TransportButton m_hoveredBtn = TransportButton::None;
    TransportButton m_pressedBtn = TransportButton::None;
};

} // namespace lg
