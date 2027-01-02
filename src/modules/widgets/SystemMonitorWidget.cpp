#include "modules/widgets/SystemMonitorWidget.h"
#include "core/AppContext.h"

#include <winsock2.h>
#include <ws2ipdef.h>
#include <iphlpapi.h>
#include <dxgi1_4.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace lg {

namespace {

std::wstring FormatRate(double kbps) {
    wchar_t buf[32]{};
    if (kbps >= 1024.0) {
        swprintf_s(buf, L"%.1f MB/s", kbps / 1024.0);
    } else if (kbps >= 10.0) {
        swprintf_s(buf, L"%.0f KB/s", kbps);
    } else {
        swprintf_s(buf, L"%.1f KB/s", std::max(0.0, kbps));
    }
    return buf;
}

} // namespace

SystemMonitorWidget::SystemMonitorWidget()
    : WidgetBase(316.0f, 128.0f, 24.0f) {}

SystemMonitorWidget::~SystemMonitorWidget() {
    Destroy();
}

bool SystemMonitorWidget::OnCreateContent() {
    if (!Context()) return false;
    IDWriteFactory* dw = Context()->Graphics().DWriteFactory();
    if (!dw) return false;

    auto makeFmt = [&](const wchar_t* fam, float sz, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT align,
                       Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) -> bool {
        if (FAILED(dw->CreateTextFormat(fam, nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                        DWRITE_FONT_STRETCH_NORMAL, sz, L"zh-CN", &out))) {
            if (FAILED(dw->CreateTextFormat(L"Microsoft YaHei UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                            DWRITE_FONT_STRETCH_NORMAL, sz, L"zh-CN", &out))) {
                return false;
            }
        }
        out->SetTextAlignment(align);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        return true;
    };

    if (!makeFmt(L"Segoe UI Variable Text", 11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, m_titleFmt) ||
        !makeFmt(L"Segoe UI Variable Display", 17.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, m_valFmt) ||
        !makeFmt(L"Segoe UI Variable Text", 10.5f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, m_subFmt)) {
        return false;
    }

    if (SUCCEEDED(dw->CreateTypography(&m_tabularTypography)) && m_tabularTypography) {
        DWRITE_FONT_FEATURE tnum{ DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1 };
        m_tabularTypography->AddFontFeature(tnum);
    }

    m_cpuHistory.assign(18, 0);
    SampleAll();
    if (OverlayHwnd() && !Context()->IsFullscreen()) {
        SetTimer(OverlayHwnd(), kTimerIdSample, 1000, nullptr);
    }
    return true;
}

void SystemMonitorWidget::OnDestroyContent() {
    if (OverlayHwnd()) {
        KillTimer(OverlayHwnd(), kTimerIdSample);
    }
    m_tabularTypography.Reset();
    m_subFmt.Reset();
    m_valFmt.Reset();
    m_titleFmt.Reset();
}

void SystemMonitorWidget::OnFullscreenStateChanged(bool isFullscreen) {
    if (!OverlayHwnd()) return;
    if (isFullscreen) {
        KillTimer(OverlayHwnd(), kTimerIdSample);
    } else {
        SampleAll();
        SetTimer(OverlayHwnd(), kTimerIdSample, 1000, nullptr);
    }
}

void SystemMonitorWidget::OnWidgetTimer(UINT_PTR timerId) {
    if (timerId == kTimerIdSample) {
        SampleAll();
        RenderNow();
    }
}

void SystemMonitorWidget::SampleAll() {
    SampleCpu();
    SampleMemory();
    SampleNetwork();
    SampleGpuVram();
}

void SystemMonitorWidget::SampleCpu() {
    FILETIME idleFt{}, kernelFt{}, userFt{};
    if (!GetSystemTimes(&idleFt, &kernelFt, &userFt)) return;
    auto toU64 = [](const FILETIME& f) -> uint64_t {
        return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
    };
    const uint64_t idle = toU64(idleFt);
    const uint64_t kernel = toU64(kernelFt);
    const uint64_t user = toU64(userFt);
    if (m_prevKernel != 0 || m_prevUser != 0) {
        const uint64_t dIdle = (idle >= m_prevIdle) ? (idle - m_prevIdle) : 0;
        const uint64_t dTot = (kernel - m_prevKernel) + (user - m_prevUser);
        if (dTot > 0) {
            m_cpuPct = std::clamp(static_cast<int>(((dTot - std::min(dIdle, dTot)) * 100ULL) / dTot), 0, 100);
        }
    }
    m_prevIdle = idle;
    m_prevKernel = kernel;
    m_prevUser = user;

    if (m_cpuHistory.size() >= 18) m_cpuHistory.pop_front();
    m_cpuHistory.push_back(m_cpuPct);
}

void SystemMonitorWidget::SampleMemory() {
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) return;
    m_ramPct = std::clamp(static_cast<int>(ms.dwMemoryLoad), 0, 100);
    constexpr double kGb = 1024.0 * 1024.0 * 1024.0;
    m_ramTotalGb = static_cast<double>(ms.ullTotalPhys) / kGb;
    m_ramUsedGb = static_cast<double>(ms.ullTotalPhys - ms.ullAvailPhys) / kGb;
}

void SystemMonitorWidget::SampleNetwork() {
    PMIB_IF_TABLE2 table = nullptr;
    if (GetIfTable2(&table) != NO_ERROR || !table) return;
    uint64_t sumIn = 0;
    uint64_t sumOut = 0;
    for (ULONG i = 0; i < table->NumEntries; ++i) {
        const MIB_IF_ROW2& r = table->Table[i];
        if (r.OperStatus != IfOperStatusUp) continue;
        if (r.Type == IF_TYPE_SOFTWARE_LOOPBACK || r.Type == IF_TYPE_TUNNEL) continue;
        if (r.InterfaceAndOperStatusFlags.FilterInterface) continue;
        if (!r.InterfaceAndOperStatusFlags.HardwareInterface) continue;
        sumIn += r.InOctets;
        sumOut += r.OutOctets;
    }
    FreeMibTable(table);

    const uint64_t now = GetTickCount64();
    if (m_prevNetTickMs != 0 && now > m_prevNetTickMs) {
        const double sec = static_cast<double>(now - m_prevNetTickMs) / 1000.0;
        if (sec > 0.05) {
            const uint64_t dIn = (sumIn >= m_prevNetIn) ? (sumIn - m_prevNetIn) : 0;
            const uint64_t dOut = (sumOut >= m_prevNetOut) ? (sumOut - m_prevNetOut) : 0;
            m_netDownKbps = (static_cast<double>(dIn) / 1024.0) / sec;
            m_netUpKbps = (static_cast<double>(dOut) / 1024.0) / sec;
        }
    }
    m_prevNetIn = sumIn;
    m_prevNetOut = sumOut;
    m_prevNetTickMs = now;
}

void SystemMonitorWidget::SampleGpuVram() {
    if (!Context()) return;
    ID3D11Device* d3d = Context()->Graphics().D3DDevice();
    if (!d3d) return;
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter3;
    if (FAILED(d3d->QueryInterface(IID_PPV_ARGS(&dxgiDev))) || !dxgiDev) return;
    if (FAILED(dxgiDev->GetAdapter(&adapter)) || !adapter) return;
    if (FAILED(adapter.As(&adapter3)) || !adapter3) return;

    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
        constexpr double kGb = 1024.0 * 1024.0 * 1024.0;
        m_vramUsedGb = static_cast<double>(info.CurrentUsage) / kGb;
        m_vramBudgetGb = static_cast<double>(info.Budget) / kGb;
    }
}

void SystemMonitorWidget::OnDrawContent(ID2D1DeviceContext* dc, float widthDip, float heightDip, bool useDarkInk) {
    using Microsoft::WRL::ComPtr;
    if (!dc || !Context()) return;

    const ThemePalette pal = Context()->CurrentThemePalette();
    ComPtr<ID2D1SolidColorBrush> priBr, secBr, accBr, warnBr, trackBr, tileBr;
    if (useDarkInk) {
        dc->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.11f, 0.19f, 0.92f), &priBr);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.12f, 0.20f, 0.32f, 0.68f), &secBr);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.08f), &trackBr);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.26f), &tileBr);
    } else {
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f), &priBr);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.88f, 0.93f, 1.0f, 0.72f), &secBr);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), &trackBr);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.07f), &tileBr);
    }
    dc->CreateSolidColorBrush(pal.accent, &accBr);
    dc->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.42f, 0.28f, 0.95f), &warnBr);

    const float pad = 14.0f;
    const float gap = 8.0f;
    const float colW = (widthDip - pad * 2.0f - gap) * 0.5f;
    const float rowH = (heightDip - pad * 2.0f - gap) * 0.5f;

    auto drawBar = [&](float x, float y, float w, float ratio, bool high) {
        if (trackBr) {
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y, x + w, y + 4.0f), 2.0f, 2.0f), trackBr.Get());
        }
        ID2D1Brush* fill = high ? warnBr.Get() : accBr.Get();
        if (fill) {
            const float fw = std::max(3.0f, w * std::clamp(ratio, 0.0f, 1.0f));
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y, x + fw, y + 4.0f), 2.0f, 2.0f), fill);
        }
    };

    // 左上：CPU + 迷你柱状趋势
    const D2D1_RECT_F rCpu = D2D1::RectF(pad, pad, pad + colW, pad + rowH);
    if (tileBr) dc->FillRoundedRectangle(D2D1::RoundedRect(rCpu, 12.0f, 12.0f), tileBr.Get());
    if (m_titleFmt && secBr) {
        dc->DrawTextW(L"CPU", 3, m_titleFmt.Get(), D2D1::RectF(rCpu.left + 10.0f, rCpu.top + 4.0f, rCpu.left + 50.0f, rCpu.top + 20.0f), secBr.Get());
    }
    if (m_valFmt && priBr) {
        wchar_t b[16]{};
        swprintf_s(b, L"%d%%", m_cpuPct);
        dc->DrawTextW(b, static_cast<UINT32>(wcslen(b)), m_valFmt.Get(),
                      D2D1::RectF(rCpu.left + 10.0f, rCpu.top + 18.0f, rCpu.left + 72.0f, rCpu.bottom - 6.0f), priBr.Get());
    }
    // 迷你柱状波形
    if (!m_cpuHistory.empty() && accBr) {
        const float chartL = rCpu.left + 64.0f;
        const float chartR = rCpu.right - 10.0f;
        const float chartB = rCpu.bottom - 8.0f;
        const float chartH = 26.0f;
        const float bw = std::max(2.0f, (chartR - chartL) / static_cast<float>(m_cpuHistory.size()) - 1.2f);
        for (size_t i = 0; i < m_cpuHistory.size(); ++i) {
            const float h = std::max(2.0f, chartH * (static_cast<float>(m_cpuHistory[i]) / 100.0f));
            const float bx = chartL + static_cast<float>(i) * (bw + 1.2f);
            ID2D1Brush* br = (m_cpuHistory[i] >= 80 && warnBr) ? warnBr.Get() : accBr.Get();
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(bx, chartB - h, bx + bw, chartB), 1.0f, 1.0f), br);
        }
    }

    // 右上：内存 RAM
    const D2D1_RECT_F rRam = D2D1::RectF(pad + colW + gap, pad, widthDip - pad, pad + rowH);
    if (tileBr) dc->FillRoundedRectangle(D2D1::RoundedRect(rRam, 12.0f, 12.0f), tileBr.Get());
    if (m_titleFmt && secBr) {
        dc->DrawTextW(L"内存 RAM", 6, m_titleFmt.Get(), D2D1::RectF(rRam.left + 10.0f, rRam.top + 4.0f, rRam.right - 10.0f, rRam.top + 20.0f), secBr.Get());
    }
    if (m_valFmt && priBr) {
        wchar_t b[32]{};
        swprintf_s(b, L"%d%%", m_ramPct);
        dc->DrawTextW(b, static_cast<UINT32>(wcslen(b)), m_valFmt.Get(),
                      D2D1::RectF(rRam.left + 10.0f, rRam.top + 16.0f, rRam.left + 64.0f, rRam.bottom - 12.0f), priBr.Get());
    }
    if (m_subFmt && secBr) {
        wchar_t b[32]{};
        swprintf_s(b, L"%.1f/%.0fG", m_ramUsedGb, m_ramTotalGb);
        m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        dc->DrawTextW(b, static_cast<UINT32>(wcslen(b)), m_subFmt.Get(),
                      D2D1::RectF(rRam.left + 58.0f, rRam.top + 20.0f, rRam.right - 10.0f, rRam.bottom - 14.0f), secBr.Get());
        m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    }
    drawBar(rRam.left + 10.0f, rRam.bottom - 10.0f, colW - 20.0f, static_cast<float>(m_ramPct) / 100.0f, m_ramPct >= 85);

    // 左下：实时网速
    const D2D1_RECT_F rNet = D2D1::RectF(pad, pad + rowH + gap, pad + colW, heightDip - pad);
    if (tileBr) dc->FillRoundedRectangle(D2D1::RoundedRect(rNet, 12.0f, 12.0f), tileBr.Get());
    if (m_titleFmt && secBr) {
        dc->DrawTextW(L"实时网络", 4, m_titleFmt.Get(), D2D1::RectF(rNet.left + 10.0f, rNet.top + 4.0f, rNet.right - 10.0f, rNet.top + 19.0f), secBr.Get());
    }
    if (m_subFmt && priBr) {
        const std::wstring downS = L"↓ " + FormatRate(m_netDownKbps);
        const std::wstring upS = L"↑ " + FormatRate(m_netUpKbps);
        dc->DrawTextW(downS.c_str(), static_cast<UINT32>(downS.size()), m_subFmt.Get(),
                      D2D1::RectF(rNet.left + 10.0f, rNet.top + 19.0f, rNet.right - 8.0f, rNet.top + 33.0f), priBr.Get());
        dc->DrawTextW(upS.c_str(), static_cast<UINT32>(upS.size()), m_subFmt.Get(),
                      D2D1::RectF(rNet.left + 10.0f, rNet.top + 32.0f, rNet.right - 8.0f, rNet.bottom - 2.0f), secBr.Get());
    }

    // 右下：GPU 显存
    const D2D1_RECT_F rGpu = D2D1::RectF(pad + colW + gap, pad + rowH + gap, widthDip - pad, heightDip - pad);
    if (tileBr) dc->FillRoundedRectangle(D2D1::RoundedRect(rGpu, 12.0f, 12.0f), tileBr.Get());
    if (m_titleFmt && secBr) {
        dc->DrawTextW(L"GPU 显存", 6, m_titleFmt.Get(), D2D1::RectF(rGpu.left + 10.0f, rGpu.top + 4.0f, rGpu.right - 10.0f, rGpu.top + 20.0f), secBr.Get());
    }
    const float vramRatio = (m_vramBudgetGb > 0.1) ? static_cast<float>(m_vramUsedGb / m_vramBudgetGb) : 0.0f;
    if (m_valFmt && priBr) {
        wchar_t b[32]{};
        swprintf_s(b, L"%.1fG", m_vramUsedGb);
        dc->DrawTextW(b, static_cast<UINT32>(wcslen(b)), m_valFmt.Get(),
                      D2D1::RectF(rGpu.left + 10.0f, rGpu.top + 16.0f, rGpu.left + 72.0f, rGpu.bottom - 12.0f), priBr.Get());
    }
    if (m_subFmt && secBr && m_vramBudgetGb > 0.1) {
        wchar_t b[24]{};
        swprintf_s(b, L"/%.0fG", m_vramBudgetGb);
        m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        dc->DrawTextW(b, static_cast<UINT32>(wcslen(b)), m_subFmt.Get(),
                      D2D1::RectF(rGpu.left + 64.0f, rGpu.top + 20.0f, rGpu.right - 10.0f, rGpu.bottom - 14.0f), secBr.Get());
        m_subFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    }
    drawBar(rGpu.left + 10.0f, rGpu.bottom - 10.0f, colW - 20.0f, vramRatio, vramRatio >= 0.85f);
}

} // namespace lg
