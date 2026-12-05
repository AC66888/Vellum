#include "modules/widgets/ClockWidget.h"
#include "core/AppContext.h"
#include "core/ConfigManager.h"

#include <winhttp.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <thread>

namespace lg {

struct ClockWidget::WeatherBridge {
    std::atomic<bool> alive{ true };
    HWND notifyHwnd = nullptr;
    std::mutex mtx;
    std::wstring tempText;
    std::wstring descText;
};

ClockWidget::ClockWidget()
    : WidgetBase(286.0f, 122.0f, 22.0f) {}

ClockWidget::~ClockWidget() {
    Destroy();
}

bool ClockWidget::OnCreateContent() {
    if (!Context()) {
        return false;
    }

    IDWriteFactory* dw = Context()->Graphics().DWriteFactory();
    if (!dw) {
        return false;
    }

    auto makeFmt = [&](float size, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT align,
                       Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) -> bool {
        if (FAILED(dw->CreateTextFormat(L"Segoe UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                        DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &out))) {
            return false;
        }
        out->SetTextAlignment(align);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        return true;
    };

    if (!makeFmt(44.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, m_timeFormat) ||
        !makeFmt(16.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, m_secFormat) ||
        !makeFmt(13.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, m_dateFormat) ||
        !makeFmt(22.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_TRAILING, m_weatherTempFormat) ||
        !makeFmt(12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING, m_weatherDescFormat)) {
        return false;
    }

    m_weatherBridge = std::make_shared<WeatherBridge>();
    m_weatherBridge->notifyHwnd = OverlayHwnd();

    RefreshTimeText();
    if (!Context()->IsFullscreen()) {
        ScheduleNextAlignedTick();
        SetTimer(OverlayHwnd(), kTimerIdWeatherRefresh, 30 * 60 * 1000, nullptr);
    }
    FetchWeatherAsync();
    return true;
}

void ClockWidget::OnDestroyContent() {
    if (m_weatherBridge) {
        m_weatherBridge->alive.store(false, std::memory_order_release);
        m_weatherBridge.reset();
    }
    CancelTickTimer();
    if (OverlayHwnd()) {
        KillTimer(OverlayHwnd(), kTimerIdWeatherRefresh);
    }
    m_weatherDescFormat.Reset();
    m_weatherTempFormat.Reset();
    m_dateFormat.Reset();
    m_secFormat.Reset();
    m_timeFormat.Reset();
}

void ClockWidget::RefreshTimeText() {
    SYSTEMTIME st{};
    GetLocalTime(&st);

    wchar_t hmBuf[16]{};
    swprintf_s(hmBuf, L"%02u:%02u", st.wHour, st.wMinute);
    m_hmText = hmBuf;

    wchar_t secBuf[8]{};
    swprintf_s(secBuf, L":%02u", st.wSecond);
    m_secText = secBuf;

    static constexpr const wchar_t* kWeekdays[7] = {
        L"星期日", L"星期一", L"星期二", L"星期三", L"星期四", L"星期五", L"星期六"
    };
    const wchar_t* weekday = kWeekdays[st.wDayOfWeek % 7];

    wchar_t dateBuf[48]{};
    swprintf_s(dateBuf, L"%04u年%02u月%02u日  %s", st.wYear, st.wMonth, st.wDay, weekday);
    m_dateText = dateBuf;
}

void ClockWidget::ScheduleNextAlignedTick() {
    if (!OverlayHwnd()) {
        return;
    }
    SYSTEMTIME st{};
    GetLocalTime(&st);
    UINT delayMs = static_cast<UINT>(std::clamp(1000 - static_cast<int>(st.wMilliseconds) + 8, 40, 1050));
    SetTimer(OverlayHwnd(), kTimerIdSecondAlign, delayMs, nullptr);
}

void ClockWidget::CancelTickTimer() {
    if (OverlayHwnd()) {
        KillTimer(OverlayHwnd(), kTimerIdSecondAlign);
    }
}

void ClockWidget::FetchWeatherAsync() {
    auto bridge = m_weatherBridge;
    if (!bridge) {
        return;
    }

    std::thread([bridge]() {
        std::string body;
        HINTERNET hSession = WinHttpOpen(L"LiquidGlass/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
        if (hSession) {
            WinHttpSetTimeouts(hSession, 4000, 4000, 4000, 4000);
            HINTERNET hConnect = WinHttpConnect(hSession, L"wttr.in", INTERNET_DEFAULT_HTTPS_PORT, 0);
            if (hConnect) {
                HINTERNET hRequest = WinHttpOpenRequest(
                    hConnect, L"GET", L"/?format=j1&lang=zh", nullptr,
                    WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
                if (hRequest) {
                    if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                        WinHttpReceiveResponse(hRequest, nullptr)) {
                        DWORD avail = 0;
                        while (WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0 && body.size() < 65536) {
                            size_t oldSize = body.size();
                            body.resize(oldSize + avail);
                            DWORD read = 0;
                            if (!WinHttpReadData(hRequest, body.data() + oldSize, avail, &read) || read == 0) {
                                body.resize(oldSize);
                                break;
                            }
                            body.resize(oldSize + read);
                        }
                    }
                    WinHttpCloseHandle(hRequest);
                }
                WinHttpCloseHandle(hConnect);
            }
            WinHttpCloseHandle(hSession);
        }

        if (!bridge->alive.load(std::memory_order_acquire)) {
            return;
        }

        std::wstring temp = L"--°C";
        std::wstring desc = L"本地天气";
        if (!body.empty()) {
            try {
                auto j = nlohmann::json::parse(body);
                if (j.contains("current_condition") && j["current_condition"].is_array() && !j["current_condition"].empty()) {
                    const auto& cc = j["current_condition"][0];
                    std::string tc = cc.value("temp_C", "");
                    if (!tc.empty()) {
                        temp = ConfigManager::Utf8ToWide(tc) + L"°C";
                    }
                    if (cc.contains("lang_zh") && cc["lang_zh"].is_array() && !cc["lang_zh"].empty()) {
                        desc = ConfigManager::Utf8ToWide(cc["lang_zh"][0].value("value", ""));
                    } else if (cc.contains("weatherDesc") && cc["weatherDesc"].is_array() && !cc["weatherDesc"].empty()) {
                        desc = ConfigManager::Utf8ToWide(cc["weatherDesc"][0].value("value", ""));
                    }
                }
            } catch (...) {
            }
        }

        {
            std::lock_guard<std::mutex> lock(bridge->mtx);
            bridge->tempText = std::move(temp);
            bridge->descText = std::move(desc);
        }
        if (bridge->notifyHwnd && bridge->alive.load(std::memory_order_acquire)) {
            PostMessageW(bridge->notifyHwnd, kMsgWeatherUpdated, 0, 0);
        }
    }).detach();
}

bool ClockWidget::OnCustomMessage(UINT msg, WPARAM /*wParam*/, LPARAM /*lParam*/, LRESULT& outResult) {
    if (msg == kMsgWeatherUpdated && m_weatherBridge) {
        {
            std::lock_guard<std::mutex> lock(m_weatherBridge->mtx);
            if (!m_weatherBridge->tempText.empty()) {
                m_tempText = m_weatherBridge->tempText;
            }
            if (!m_weatherBridge->descText.empty()) {
                m_weatherDesc = m_weatherBridge->descText;
            }
        }
        RenderNow();
        outResult = 0;
        return true;
    }
    return false;
}

void ClockWidget::OnWidgetTimer(UINT_PTR timerId) {
    if (timerId == kTimerIdSecondAlign) {
        CancelTickTimer();
        RefreshTimeText();
        RenderNow();
        ScheduleNextAlignedTick();
    } else if (timerId == kTimerIdWeatherRefresh) {
        FetchWeatherAsync();
    }
}

void ClockWidget::OnFullscreenStateChanged(bool isFullscreen) {
    if (isFullscreen) {
        CancelTickTimer();
    } else {
        RefreshTimeText();
        ScheduleNextAlignedTick();
    }
}

void ClockWidget::OnDrawContent(ID2D1DeviceContext* dc, float widthDip, float heightDip, bool /*isLightTheme*/) {
    using Microsoft::WRL::ComPtr;

    // 液态玻璃上统一使用高对比度纯净白字 + 柔和阴影，在深浅壁纸上均通透清晰
    ComPtr<ID2D1SolidColorBrush> shadowBrush;
    ComPtr<ID2D1SolidColorBrush> primaryBrush;
    ComPtr<ID2D1SolidColorBrush> secondaryBrush;
    ComPtr<ID2D1SolidColorBrush> sunBrush;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.26f), &shadowBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f), &primaryBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.92f, 0.96f, 1.0f, 0.80f), &secondaryBrush);
    dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.84f, 0.36f, 0.95f), &sunBrush);

    // 时间（带轻微投影增强液态玻璃可读性）
    if (m_timeFormat && primaryBrush) {
        D2D1_RECT_F timeRect = D2D1::RectF(20.0f, 14.0f, 160.0f, 70.0f);
        if (shadowBrush) {
            dc->DrawTextW(m_hmText.c_str(), static_cast<UINT32>(m_hmText.size()), m_timeFormat.Get(),
                          D2D1::RectF(timeRect.left, timeRect.top + 1.0f, timeRect.right, timeRect.bottom + 1.0f),
                          shadowBrush.Get());
        }
        dc->DrawTextW(m_hmText.c_str(), static_cast<UINT32>(m_hmText.size()), m_timeFormat.Get(), timeRect, primaryBrush.Get());
    }

    if (m_secFormat && secondaryBrush) {
        D2D1_RECT_F secRect = D2D1::RectF(156.0f, 34.0f, 196.0f, 64.0f);
        dc->DrawTextW(m_secText.c_str(), static_cast<UINT32>(m_secText.size()), m_secFormat.Get(), secRect, secondaryBrush.Get());
    }

    // 右上角液态玻璃天气区（温度 + 太阳微光点 + 天气描述）
    if (sunBrush) {
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(widthDip - 84.0f, 33.0f), 6.0f, 6.0f), sunBrush.Get());
    }
    if (m_weatherTempFormat && primaryBrush) {
        D2D1_RECT_F tempRect = D2D1::RectF(widthDip - 80.0f, 16.0f, widthDip - 18.0f, 48.0f);
        dc->DrawTextW(m_tempText.c_str(), static_cast<UINT32>(m_tempText.size()), m_weatherTempFormat.Get(), tempRect, primaryBrush.Get());
    }
    if (m_weatherDescFormat && secondaryBrush) {
        D2D1_RECT_F descRect = D2D1::RectF(widthDip - 110.0f, 46.0f, widthDip - 18.0f, 68.0f);
        dc->DrawTextW(m_weatherDesc.c_str(), static_cast<UINT32>(m_weatherDesc.size()), m_weatherDescFormat.Get(), descRect, secondaryBrush.Get());
    }

    // 底部日期与星期
    if (m_dateFormat && secondaryBrush) {
        D2D1_RECT_F dateRect = D2D1::RectF(22.0f, 80.0f, widthDip - 18.0f, heightDip - 12.0f);
        dc->DrawTextW(m_dateText.c_str(), static_cast<UINT32>(m_dateText.size()), m_dateFormat.Get(), dateRect, secondaryBrush.Get());
    }
}

} // namespace lg
