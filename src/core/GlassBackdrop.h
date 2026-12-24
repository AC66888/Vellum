#pragma once

#include <windows.h>
#include <d2d1_1.h>
#include <dwmapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <string>

namespace lg {

// 统一的双层液态玻璃背板工具：
// 1. 禁用 Win11 默认 8DIP 固定圆角 (DWMWCP_DONOTROUND)、默认 1px 白边 (DWMWA_COLOR_NONE) 与非客户区阴影 (DWMNCRP_DISABLED)
// 2. 不调用 DwmExtendFrameIntoClientArea(-1)，确保 SetWindowRgn 的精确大圆角裁剪 100% 生效
// 3. 按当前显示器物理像素 (radiusDip * dpiScale) 裁剪并向内微缩 1px，使顶层 D2D 1.15px 高光描边严丝合缝包裹毛玻璃
namespace GlassBackdrop {

// 玻璃绘制诊断：确认壁纸采样是否真的落在正确位置（只写前若干条，不影响性能）
inline void LogGlassDiag(const wchar_t* fmt, ...) {
    wchar_t tempPath[MAX_PATH]{};
    if (GetTempPathW(MAX_PATH, tempPath) == 0) {
        return;
    }
    const std::wstring logPath = std::wstring(tempPath) + L"lg_glass.log";
    wchar_t body[768]{};
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(body, _TRUNCATE, fmt, args);
    va_end(args);
    wchar_t line[896]{};
    swprintf_s(line, L"%s\n", body);
    HANDLE hf = CreateFileW(logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        return;
    }
    char utf8[1792]{};
    const int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8, sizeof(utf8), nullptr, nullptr);
    if (n > 1) {
        DWORD written = 0;
        WriteFile(hf, utf8, static_cast<DWORD>(n - 1), &written, nullptr);
    }
    CloseHandle(hf);
}

enum WINDOWCOMPOSITIONATTRIB {
    WCA_ACCENT_POLICY = 19
};

enum ACCENT_STATE {
    ACCENT_DISABLED = 0,
    ACCENT_ENABLE_BLURBEHIND = 3,
    ACCENT_ENABLE_ACRYLICBLURBEHIND = 4
};

struct ACCENT_POLICY {
    int AccentState;
    int AccentFlags;
    DWORD GradientColor;
    int AnimationId;
};

struct WINDOWCOMPOSITIONATTRIBDATA {
    WINDOWCOMPOSITIONATTRIB Attrib;
    PVOID pvData;
    SIZE_T cbData;
};

using SetWindowCompositionAttributeFn = BOOL(WINAPI*)(HWND, WINDOWCOMPOSITIONATTRIBDATA*);

inline void ApplyAcrylic(HWND backdropHwnd, DWORD gradientColor = 0x06000000u) {
    if (!backdropHwnd) {
        return;
    }

    const DWMNCRENDERINGPOLICY ncrp = DWMNCRP_DISABLED;
    DwmSetWindowAttribute(backdropHwnd, DWMWA_NCRENDERING_POLICY, &ncrp, sizeof(ncrp));

    // 关键：禁止 Win11 强制覆写为 8 DIP 固定圆角，交由下方精确 DPI 缩放的 CreateRoundRectRgn 控制
    const DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_DONOTROUND;
    DwmSetWindowAttribute(backdropHwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));

    const COLORREF noBorder = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(backdropHwnd, DWMWA_BORDER_COLOR, &noBorder, sizeof(noBorder));

    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    if (!hUser32) {
        return;
    }
    auto setCompAttr = reinterpret_cast<SetWindowCompositionAttributeFn>(
        GetProcAddress(hUser32, "SetWindowCompositionAttribute"));
    if (!setCompAttr) {
        return;
    }

    ACCENT_POLICY policy{};
    policy.AccentState = ACCENT_ENABLE_ACRYLICBLURBEHIND;
    policy.AccentFlags = 0;
    policy.GradientColor = gradientColor;
    policy.AnimationId = 0;

    WINDOWCOMPOSITIONATTRIBDATA data{};
    data.Attrib = WCA_ACCENT_POLICY;
    data.pvData = &policy;
    data.cbData = sizeof(policy);
    setCompAttr(backdropHwnd, &data);
}

inline void ApplyRoundedClip(HWND backdropHwnd, int widthPx, int heightPx, float radiusDip, float dpiScale) {
    if (!backdropHwnd || widthPx <= 2 || heightPx <= 2) {
        return;
    }

    // 向内微缩 1 物理像素，防止 Acrylic 高斯核边缘在 D2D 高光描边外侧露出 1px 溢出或毛刺
    constexpr int kInsetPx = 1;
    int rPx = static_cast<int>(std::lround(radiusDip * dpiScale));
    int innerR = std::max(rPx - kInsetPx, 1);
    int maxR = std::min(widthPx - kInsetPx * 2, heightPx - kInsetPx * 2) / 2;
    innerR = std::min(innerR, std::max(maxR, 1));

    int diameter = innerR * 2;
    HRGN hRgn = CreateRoundRectRgn(
        kInsetPx,
        kInsetPx,
        widthPx - kInsetPx + 1,
        heightPx - kInsetPx + 1,
        diameter,
        diameter);
    if (hRgn && !SetWindowRgn(backdropHwnd, hRgn, TRUE)) {
        DeleteObject(hRgn);
    }
}

inline LRESULT HandleBackdropMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }
    if (msg == WM_ERASEBKGND) {
        return 1;
    }
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// 纯 Direct2D GPU 硬件级液态玻璃表面渲染：
// 1. 直接裁剪到抗锯齿圆角几何并采样 GPU 预模糊+鲜活度增强壁纸纹理（屏幕像素 1:1 对齐）
// 2. 零 GDI SetWindowRgn、零 Win11 DWM Acrylic 黑白块/直角溢出/缩放卡顿
// 3. 叠加液态玻璃折射底色、顶部曲面高光、底部内散射反光与 1px 渐变玻璃高光描边
inline void DrawLiquidGlassSurface(
    ID2D1DeviceContext* dc,
    ID2D1Factory1* factory,
    ID2D1Bitmap1* blurredWallpaper,
    const RECT& monRect,
    const D2D1_RECT_F& localRect,
    float cornerRadius,
    float screenLeftPx,
    float screenTopPx,
    float dpiScale,
    float alpha,
    bool isLightTheme,
    bool isHighlighted = false) {
    if (!dc || !factory || alpha <= 0.005f) {
        return;
    }
    using Microsoft::WRL::ComPtr;
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(localRect, cornerRadius, cornerRadius);

    ComPtr<ID2D1RoundedRectangleGeometry> clipGeom;
    ComPtr<ID2D1Layer> clipLayer;
    if (SUCCEEDED(factory->CreateRoundedRectangleGeometry(rr, &clipGeom)) &&
        SUCCEEDED(dc->CreateLayer(&clipLayer))) {
        dc->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clipGeom.Get()), clipLayer.Get());

        // 1. 苹果级高通透液态玻璃折射采样（轻度 1.025x 凸透镜折射 + 0.62 高透混合，清晰透出下方真实桌面绝不发灰发雾）
        if (blurredWallpaper) {
            const float monW = static_cast<float>(std::max(1L, monRect.right - monRect.left));
            const float monH = static_cast<float>(std::max(1L, monRect.bottom - monRect.top));
            const D2D1_SIZE_F bmpSz = blurredWallpaper->GetSize();
            const float rectWpx = (localRect.right - localRect.left) * dpiScale;
            const float rectHpx = (localRect.bottom - localRect.top) * dpiScale;

            float u0 = (screenLeftPx - static_cast<float>(monRect.left)) / monW;
            float v0 = (screenTopPx - static_cast<float>(monRect.top)) / monH;
            float u1 = (screenLeftPx + rectWpx - static_cast<float>(monRect.left)) / monW;
            float v1 = (screenTopPx + rectHpx - static_cast<float>(monRect.top)) / monH;

            // screenLeftPx/screenTopPx 语义 = 承载 localRect 的那个窗口在屏幕上的原点（物理像素）。
            // 这里补上 localRect 在窗口内的偏移，得到 rect 的绝对屏幕位置。
            // 调用方只传窗口原点，杜绝"窗口位置"和"采样位置"各算一套导致错位几百像素。
            u0 += (localRect.left * dpiScale) / monW;
            u1 += (localRect.left * dpiScale) / monW;
            v0 += (localRect.top * dpiScale) / monH;
            v1 += (localRect.top * dpiScale) / monH;

            // 模拟真实玻璃微凸透镜折射感（向中心微缩 1.25% UV）
            float du = (u1 - u0) * 0.0125f;
            float dv = (v1 - v0) * 0.0125f;
            u0 = std::clamp(u0 + du, 0.0f, 1.0f);
            v0 = std::clamp(v0 + dv, 0.0f, 1.0f);
            u1 = std::clamp(u1 - du, 0.0f, 1.0f);
            v1 = std::clamp(v1 - dv, 0.0f, 1.0f);

            if (u1 > u0 && v1 > v0) {
                D2D1_RECT_F srcR = D2D1::RectF(u0 * bmpSz.width, v0 * bmpSz.height, u1 * bmpSz.width, v1 * bmpSz.height);
                // 对标 iOS 液态玻璃：0.82 强透让壁纸原色透出来，仅保留柔和微折射，绝不发灰发雾
                dc->DrawBitmap(blurredWallpaper, localRect, alpha * 0.88f, D2D1_INTERPOLATION_MODE_LINEAR, srcR);
                static int s_glassOk = 0;
                if (s_glassOk < 12) {
                    ++s_glassOk;
                    LogGlassDiag(L"DRAW rect=%.0fx%.0f screen=%.0f,%.0f uv=%.3f,%.3f-%.3f,%.3f bmp=%.0fx%.0f alpha=%.2f",
                                 static_cast<double>(localRect.right - localRect.left),
                                 static_cast<double>(localRect.bottom - localRect.top),
                                 static_cast<double>(screenLeftPx), static_cast<double>(screenTopPx),
                                 static_cast<double>(u0), static_cast<double>(v0),
                                 static_cast<double>(u1), static_cast<double>(v1),
                                 static_cast<double>(bmpSz.width), static_cast<double>(bmpSz.height),
                                 static_cast<double>(alpha));
                }
            } else {
                static int s_glassSkip = 0;
                if (s_glassSkip < 12) {
                    ++s_glassSkip;
                    LogGlassDiag(L"SKIP rect=%.0fx%.0f screen=%.0f,%.0f uv=%.3f,%.3f-%.3f,%.3f",
                                 static_cast<double>(localRect.right - localRect.left),
                                 static_cast<double>(localRect.bottom - localRect.top),
                                 static_cast<double>(screenLeftPx), static_cast<double>(screenTopPx),
                                 static_cast<double>(u0), static_cast<double>(v0),
                                 static_cast<double>(u1), static_cast<double>(v1));
                }
            }
        } else {
            static int s_glassNull = 0;
            if (s_glassNull < 12) {
                ++s_glassNull;
                LogGlassDiag(L"NULL-WALLPAPER rect=%.0fx%.0f screen=%.0f,%.0f",
                             static_cast<double>(localRect.right - localRect.left),
                             static_cast<double>(localRect.bottom - localRect.top),
                             static_cast<double>(screenLeftPx), static_cast<double>(screenTopPx));
            }
        }

        // 2. 极轻晶体水膜（几乎全透明，仅在暗壁纸上微提清透轮廓）
        D2D1_GRADIENT_STOP baseStops[2]{};
        if (isLightTheme) {
            baseStops[0] = { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.030f * alpha) };
            baseStops[1] = { 1.0f, D2D1::ColorF(0.92f, 0.96f, 1.0f, 0.008f * alpha) };
        } else {
            baseStops[0] = { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.018f * alpha) };
            baseStops[1] = { 1.0f, D2D1::ColorF(0.88f, 0.94f, 1.0f, 0.006f * alpha) };
        }
        ComPtr<ID2D1GradientStopCollection> baseCol;
        if (SUCCEEDED(dc->CreateGradientStopCollection(baseStops, 2, &baseCol))) {
            ComPtr<ID2D1LinearGradientBrush> baseBr;
            if (SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(localRect.left, localRect.top),
                                                        D2D1::Point2F(localRect.left, localRect.bottom)),
                    baseCol.Get(), &baseBr))) {
                dc->FillRectangle(localRect, baseBr.Get());
            }
        }

        // 3. 顶部微折射水光带（iOS 的高光是一条细锐亮线，不是一大片白雾）
        D2D1_RECT_F topSheen = localRect;
        topSheen.bottom = localRect.top + std::min((localRect.bottom - localRect.top) * 0.09f, 9.0f);
        D2D1_GRADIENT_STOP sheenStops[2]{
            { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f * alpha) },
            { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f) }
        };
        ComPtr<ID2D1GradientStopCollection> sheenCol;
        if (SUCCEEDED(dc->CreateGradientStopCollection(sheenStops, 2, &sheenCol))) {
            ComPtr<ID2D1LinearGradientBrush> sheenBr;
            if (SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(topSheen.left, topSheen.top),
                                                        D2D1::Point2F(topSheen.left, topSheen.bottom)),
                    sheenCol.Get(), &sheenBr))) {
                dc->FillRectangle(topSheen, sheenBr.Get());
            }
        }

        // 5. 柔和内侧玻璃反光（摒弃刺眼纯白框，仅保留顶部微弱高光与底部暗槽质感）
        {
            D2D1_GRADIENT_STOP dispStops[3]{
                { 0.0f, D2D1::ColorF(0.85f, 0.96f, 1.0f, 0.12f * alpha) },
                { 0.45f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.01f * alpha) },
                { 1.0f, D2D1::ColorF(0.76f, 0.84f, 1.0f, 0.06f * alpha) }
            };
            ComPtr<ID2D1GradientStopCollection> dispCol;
            if (SUCCEEDED(dc->CreateGradientStopCollection(dispStops, 3, &dispCol))) {
                ComPtr<ID2D1LinearGradientBrush> dispBr;
                if (SUCCEEDED(dc->CreateLinearGradientBrush(
                        D2D1::LinearGradientBrushProperties(
                            D2D1::Point2F(localRect.left, localRect.top),
                            D2D1::Point2F(localRect.left, localRect.bottom)),
                        dispCol.Get(), &dispBr))) {
                    dc->DrawRoundedRectangle(rr, dispBr.Get(), 1.0f);
                }
            }
        }

        // 4. 底部极轻光学回光
        D2D1_RECT_F botGlow = localRect;
        botGlow.top = localRect.bottom - std::min((localRect.bottom - localRect.top) * 0.12f, 14.0f);
        D2D1_GRADIENT_STOP botStops[2]{
            { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.0f) },
            { 1.0f, D2D1::ColorF(0.92f, 0.97f, 1.0f, 0.06f * alpha) }
        };
        ComPtr<ID2D1GradientStopCollection> botCol;
        if (SUCCEEDED(dc->CreateGradientStopCollection(botStops, 2, &botCol))) {
            ComPtr<ID2D1LinearGradientBrush> botBr;
            if (SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(botGlow.left, botGlow.top),
                                                        D2D1::Point2F(botGlow.left, botGlow.bottom)),
                    botCol.Get(), &botBr))) {
                dc->FillRectangle(botGlow, botBr.Get());
            }
        }

        dc->PopLayer();
    }

    // 5. 外圈深色压边 + 内圈极细顶部玻璃高光（彻底消除刺眼白边）
    ComPtr<ID2D1SolidColorBrush> outerRim;
    if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.36f * alpha), &outerRim))) {
        dc->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(localRect.left + 0.4f, localRect.top + 0.4f,
                                          localRect.right - 0.4f, localRect.bottom - 0.4f),
                              std::max(cornerRadius - 0.4f, 1.0f), std::max(cornerRadius - 0.4f, 1.0f)),
            outerRim.Get(), 0.85f);
    }

    D2D1_GRADIENT_STOP rimStops[4]{};
    if (isHighlighted) {
        rimStops[0] = { 0.0f, D2D1::ColorF(0.75f, 0.94f, 1.0f, 0.48f * alpha) };
        rimStops[1] = { 0.35f, D2D1::ColorF(0.55f, 0.84f, 1.0f, 0.14f * alpha) };
        rimStops[2] = { 0.70f, D2D1::ColorF(0.60f, 0.88f, 1.0f, 0.08f * alpha) };
        rimStops[3] = { 1.0f, D2D1::ColorF(0.85f, 0.96f, 1.0f, 0.24f * alpha) };
    } else {
        rimStops[0] = { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.28f * alpha) };
        rimStops[1] = { 0.28f, D2D1::ColorF(0.92f, 0.97f, 1.0f, 0.06f * alpha) };
        rimStops[2] = { 0.75f, D2D1::ColorF(0.88f, 0.95f, 1.0f, 0.03f * alpha) };
        rimStops[3] = { 1.0f, D2D1::ColorF(0.95f, 0.98f, 1.0f, 0.14f * alpha) };
    }
    ComPtr<ID2D1GradientStopCollection> rimCol;
    if (SUCCEEDED(dc->CreateGradientStopCollection(rimStops, 4, &rimCol))) {
        ComPtr<ID2D1LinearGradientBrush> rimBr;
        if (SUCCEEDED(dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(localRect.left, localRect.top),
                                                    D2D1::Point2F(localRect.left, localRect.bottom)),
                rimCol.Get(), &rimBr))) {
            dc->DrawRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(localRect.left + 0.9f, localRect.top + 0.9f,
                                              localRect.right - 0.9f, localRect.bottom - 0.9f),
                                  std::max(cornerRadius - 0.9f, 1.0f), std::max(cornerRadius - 0.9f, 1.0f)),
                rimBr.Get(), isHighlighted ? 1.2f : 0.85f);
        }
    }
}

} // namespace GlassBackdrop
} // namespace lg
