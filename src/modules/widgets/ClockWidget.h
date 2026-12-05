#pragma once

#include <dwrite.h>
#include <wrl/client.h>
#include <memory>
#include <string>

#include "modules/widgets/WidgetBase.h"

namespace lg {

class ClockWidget final : public WidgetBase {
public:
    ClockWidget();
    ~ClockWidget() override;

protected:
    bool OnCreateContent() override;
    void OnDestroyContent() override;
    void OnDrawContent(ID2D1DeviceContext* dc, float widthDip, float heightDip, bool isLightTheme) override;
    void OnWidgetTimer(UINT_PTR timerId) override;
    bool OnCustomMessage(UINT msg, WPARAM wParam, LPARAM lParam, LRESULT& outResult) override;
    void OnFullscreenStateChanged(bool isFullscreen) override;

private:
    struct WeatherBridge;
    static constexpr UINT_PTR kTimerIdSecondAlign = 1001;
    static constexpr UINT_PTR kTimerIdWeatherRefresh = 1002;
    static constexpr UINT kMsgWeatherUpdated = WM_APP + 220;

    void RefreshTimeText();
    void ScheduleNextAlignedTick();
    void CancelTickTimer();
    void FetchWeatherAsync();

    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_timeFormat;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_secFormat;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_dateFormat;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_weatherTempFormat;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_weatherDescFormat;

    std::shared_ptr<WeatherBridge> m_weatherBridge;
    std::wstring m_hmText;
    std::wstring m_secText;
    std::wstring m_dateText;
    std::wstring m_tempText = L"--°C";
    std::wstring m_weatherDesc = L"获取天气...";
};

} // namespace lg
