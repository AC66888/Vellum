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
    enum class WeatherKind {
        Unknown = 0,
        Clear,
        PartlyCloudy,
        Cloudy,
        Rain,
        Snow,
        Fog,
        Thunder
    };

    struct WeatherBridge;
    static constexpr UINT_PTR kTimerIdSecondAlign = 1001;
    static constexpr UINT_PTR kTimerIdWeatherRefresh = 1002;
    static constexpr UINT kMsgWeatherUpdated = WM_APP + 220;
    static constexpr UINT kMenuIdRefreshWeather = 42101;
    static constexpr UINT kMenuIdSetCity = 42102;
    static constexpr UINT kMenuIdToggleSeconds = 42103;
    static constexpr UINT kMenuIdToggle12Hour = 42104;

    void RefreshTimeText();
    void ScheduleNextAlignedTick();
    void CancelTickTimer();
    void LoadWeatherCache();
    void FetchWeatherAsync();
    void PromptWeatherCity();
    bool HitTestWeatherArea(float dipX, float dipY) const;
    void DrawWeatherIcon(ID2D1DeviceContext* dc, float cx, float cy, WeatherKind kind, bool isNight, bool useDarkInk) const;

    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_timeFormat;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_secFormat;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_dateFormat;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_metaFormat;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_weatherTempFormat;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_weatherDescFormat;
    Microsoft::WRL::ComPtr<IDWriteTypography> m_tabularTypography;

    std::shared_ptr<WeatherBridge> m_weatherBridge;
    std::wstring m_hmText;
    std::wstring m_secText;
    std::wstring m_dateText;
    std::wstring m_tempText = L"--°";
    std::wstring m_weatherDesc = L"获取中";
    std::wstring m_weatherMeta;
    WeatherKind m_weatherKind = WeatherKind::Cloudy;
    bool m_isNight = false;
    bool m_showSeconds = true;
    bool m_use12Hour = false;
    bool m_hoverWeather = false;
    bool m_pressedWeather = false;
    int m_weatherFailStreak = 0;
};

} // namespace lg
