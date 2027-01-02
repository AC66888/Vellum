#pragma once

#include <dwrite.h>
#include <wrl/client.h>
#include <cstdint>
#include <deque>
#include <string>

#include "modules/widgets/WidgetBase.h"

namespace lg {

class SystemMonitorWidget final : public WidgetBase {
public:
    SystemMonitorWidget();
    ~SystemMonitorWidget() override;

protected:
    bool OnCreateContent() override;
    void OnDestroyContent() override;
    void OnDrawContent(ID2D1DeviceContext* dc, float widthDip, float heightDip, bool useDarkInk) override;
    void OnWidgetTimer(UINT_PTR timerId) override;
    void OnFullscreenStateChanged(bool isFullscreen) override;

private:
    static constexpr UINT_PTR kTimerIdSample = 2601;

    void SampleAll();
    void SampleCpu();
    void SampleMemory();
    void SampleNetwork();
    void SampleGpuVram();

    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_titleFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_valFmt;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> m_subFmt;
    Microsoft::WRL::ComPtr<IDWriteTypography> m_tabularTypography;

    int m_cpuPct = 0;
    int m_ramPct = 0;
    double m_ramUsedGb = 0.0;
    double m_ramTotalGb = 0.0;
    double m_netDownKbps = 0.0;
    double m_netUpKbps = 0.0;
    double m_vramUsedGb = 0.0;
    double m_vramBudgetGb = 0.0;

    uint64_t m_prevIdle = 0;
    uint64_t m_prevKernel = 0;
    uint64_t m_prevUser = 0;
    uint64_t m_prevNetIn = 0;
    uint64_t m_prevNetOut = 0;
    uint64_t m_prevNetTickMs = 0;

    std::deque<int> m_cpuHistory;
};

} // namespace lg
