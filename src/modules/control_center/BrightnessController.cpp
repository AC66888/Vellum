#include "modules/control_center/BrightnessController.h"

#include <wbemidl.h>
#include <oleauto.h>
#include <wrl/client.h>
#include <physicalmonitorenumerationapi.h>
#include <highlevelmonitorconfigurationapi.h>
#include <algorithm>
#include <chrono>
#include <string>
#include <vector>

namespace lg {

namespace {

using Microsoft::WRL::ComPtr;

// WMI root\wmi 内置屏（笔记本 eDP 面板）亮度会话
struct WmiBrightnessSession {
    ComPtr<IWbemServices> svc;
    ComPtr<IWbemClassObject> methodInParamDef;
    std::wstring instanceRelPath;
    bool ready = false;

    void Reset() {
        methodInParamDef.Reset();
        svc.Reset();
        instanceRelPath.clear();
        ready = false;
    }

    bool Init(int& outCurrentPct) {
        Reset();
        ComPtr<IWbemLocator> locator;
        if (FAILED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&locator))) || !locator) {
            return false;
        }
        BSTR ns = SysAllocString(L"ROOT\\WMI");
        HRESULT hr = locator->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &svc);
        SysFreeString(ns);
        if (FAILED(hr) || !svc) {
            return false;
        }
        CoSetProxyBlanket(
            svc.Get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
            RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);

        BSTR wql = SysAllocString(L"WQL");
        BSTR qRead = SysAllocString(L"SELECT CurrentBrightness, InstanceName FROM WmiMonitorBrightness");
        ComPtr<IEnumWbemClassObject> enumRead;
        hr = svc->ExecQuery(wql, qRead, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &enumRead);
        SysFreeString(qRead);
        if (SUCCEEDED(hr) && enumRead) {
            ComPtr<IWbemClassObject> obj;
            ULONG ret = 0;
            if (SUCCEEDED(enumRead->Next(1500, 1, &obj, &ret)) && ret == 1 && obj) {
                VARIANT vtB{};
                VariantInit(&vtB);
                if (SUCCEEDED(obj->Get(L"CurrentBrightness", 0, &vtB, nullptr, nullptr))) {
                    if (vtB.vt == VT_UI1) {
                        outCurrentPct = std::clamp(static_cast<int>(vtB.bVal), 0, 100);
                    } else if (vtB.vt == VT_I4) {
                        outCurrentPct = std::clamp(static_cast<int>(vtB.lVal), 0, 100);
                    }
                    VariantClear(&vtB);
                }
            }
        }

        BSTR qMeth = SysAllocString(L"SELECT * FROM WmiMonitorBrightnessMethods");
        ComPtr<IEnumWbemClassObject> enumMeth;
        hr = svc->ExecQuery(wql, qMeth, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &enumMeth);
        SysFreeString(qMeth);
        SysFreeString(wql);
        if (FAILED(hr) || !enumMeth) {
            return false;
        }

        ComPtr<IWbemClassObject> instObj;
        ULONG ret = 0;
        if (FAILED(enumMeth->Next(1500, 1, &instObj, &ret)) || ret != 1 || !instObj) {
            return false;
        }

        VARIANT vtPath{};
        VariantInit(&vtPath);
        if (SUCCEEDED(instObj->Get(L"__RELPATH", 0, &vtPath, nullptr, nullptr))) {
            if (vtPath.vt == VT_BSTR && vtPath.bstrVal) {
                instanceRelPath = vtPath.bstrVal;
            }
            VariantClear(&vtPath);
        }
        if (instanceRelPath.empty()) {
            return false;
        }

        BSTR clsName = SysAllocString(L"WmiMonitorBrightnessMethods");
        ComPtr<IWbemClassObject> clsObj;
        hr = svc->GetObject(clsName, 0, nullptr, &clsObj, nullptr);
        SysFreeString(clsName);
        if (FAILED(hr) || !clsObj) {
            return false;
        }
        if (FAILED(clsObj->GetMethod(L"WmiSetBrightness", 0, &methodInParamDef, nullptr)) || !methodInParamDef) {
            return false;
        }

        ready = true;
        return true;
    }

    bool SetBrightness(int percent) {
        if (!ready || !svc || !methodInParamDef || instanceRelPath.empty()) {
            return false;
        }
        ComPtr<IWbemClassObject> inInst;
        if (FAILED(methodInParamDef->SpawnInstance(0, &inInst)) || !inInst) {
            return false;
        }
        VARIANT vtTimeout{};
        vtTimeout.vt = VT_I4;
        vtTimeout.lVal = 0;
        inInst->Put(L"Timeout", 0, &vtTimeout, 0);

        VARIANT vtLevel{};
        vtLevel.vt = VT_UI1;
        vtLevel.bVal = static_cast<BYTE>(std::clamp(percent, 0, 100));
        inInst->Put(L"Brightness", 0, &vtLevel, 0);

        BSTR relPath = SysAllocString(instanceRelPath.c_str());
        BSTR methName = SysAllocString(L"WmiSetBrightness");
        ComPtr<IWbemClassObject> outInst;
        HRESULT hr = svc->ExecMethod(relPath, methName, 0, nullptr, inInst.Get(), &outInst, nullptr);
        SysFreeString(relPath);
        SysFreeString(methName);
        return SUCCEEDED(hr);
    }
};

struct DdcMonitorSlot {
    PHYSICAL_MONITOR pm{};
    DWORD minB = 0;
    DWORD maxB = 100;
    int currentPct = 50;
    std::wstring name;
};

void EnumAllDdcMonitors(std::vector<DdcMonitorSlot>& outSlots) {
    for (auto& s : outSlots) {
        DestroyPhysicalMonitor(s.pm.hPhysicalMonitor);
    }
    outSlots.clear();

    std::vector<HMONITOR> hmons;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hm, HDC, LPRECT, LPARAM lp) -> BOOL {
        reinterpret_cast<std::vector<HMONITOR>*>(lp)->push_back(hm);
        return TRUE;
    }, reinterpret_cast<LPARAM>(&hmons));

    int extIdx = 0;
    for (HMONITOR hm : hmons) {
        DWORD count = 0;
        if (!GetNumberOfPhysicalMonitorsFromHMONITOR(hm, &count) || count == 0) {
            continue;
        }
        std::vector<PHYSICAL_MONITOR> pms(count);
        if (!GetPhysicalMonitorsFromHMONITOR(hm, count, pms.data())) {
            continue;
        }
        for (DWORD i = 0; i < count; ++i) {
            DWORD minB = 0, curB = 50, maxB = 100;
            if (GetMonitorBrightness(pms[i].hPhysicalMonitor, &minB, &curB, &maxB) && maxB > minB) {
                ++extIdx;
                DdcMonitorSlot slot{};
                slot.pm = pms[i];
                slot.minB = minB;
                slot.maxB = maxB;
                slot.currentPct = std::clamp(static_cast<int>((curB - minB) * 100 / (maxB - minB)), 0, 100);
                std::wstring desc(pms[i].szPhysicalMonitorDescription);
                slot.name = desc.empty() ? (L"外接显示器 " + std::to_wstring(extIdx)) : desc;
                outSlots.push_back(std::move(slot));
            } else {
                DestroyPhysicalMonitor(pms[i].hPhysicalMonitor);
            }
        }
    }
}

} // namespace

BrightnessController::~BrightnessController() {
    Shutdown();
}

void BrightnessController::Initialize(HWND notifyHwnd, UINT notifyMsg) {
    Shutdown();
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_notifyHwnd = notifyHwnd;
        m_notifyMsg = notifyMsg;
        m_stop.store(false, std::memory_order_release);
        m_supported.store(false, std::memory_order_release);
        m_pendingAllPercent = -1;
        m_pendingSingleIndex = -1;
        m_pendingSinglePercent = -1;
        m_refreshRequested = false;
        m_displays.clear();
    }

    m_worker = std::thread(&BrightnessController::WorkerLoop, this);
}

void BrightnessController::Shutdown() {
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_stop.store(true, std::memory_order_release);
    }
    m_cv.notify_all();
    if (m_worker.joinable()) {
        m_worker.join();
    }
    m_notifyHwnd = nullptr;
}

void BrightnessController::AddListener(void* token, std::function<void()> cb) {
    RemoveListener(token);
    if (token && cb) {
        m_listeners.emplace_back(token, std::move(cb));
    }
}

void BrightnessController::RemoveListener(void* token) {
    m_listeners.erase(
        std::remove_if(m_listeners.begin(), m_listeners.end(),
                       [token](const auto& p) { return p.first == token; }),
        m_listeners.end());
}

void BrightnessController::NotifyListeners() {
    auto copy = m_listeners;
    for (const auto& [tok, fn] : copy) {
        if (fn) fn();
    }
}

void BrightnessController::HandleHostNotify() {
    NotifyListeners();
}

std::vector<DisplayBrightnessInfo> BrightnessController::Displays() const {
    std::lock_guard<std::mutex> lock(m_mtx);
    return m_displays;
}

void BrightnessController::SetBrightnessAsync(int percent) {
    if (!m_supported.load(std::memory_order_acquire)) {
        return;
    }
    percent = std::clamp(percent, 0, 100);
    m_currentPercent.store(percent, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_pendingAllPercent = percent;
        for (auto& d : m_displays) {
            d.percent = percent;
        }
    }
    m_cv.notify_one();
    NotifyListeners();
}

void BrightnessController::SetDisplayBrightnessAsync(int displayIndex, int percent) {
    if (!m_supported.load(std::memory_order_acquire) || displayIndex < 0) {
        return;
    }
    percent = std::clamp(percent, 0, 100);
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        if (static_cast<size_t>(displayIndex) >= m_displays.size()) {
            return;
        }
        m_displays[static_cast<size_t>(displayIndex)].percent = percent;
        if (displayIndex == 0) {
            m_currentPercent.store(percent, std::memory_order_release);
        }
        m_pendingSingleIndex = displayIndex;
        m_pendingSinglePercent = percent;
    }
    m_cv.notify_one();
    NotifyListeners();
}

void BrightnessController::RefreshDisplaysAsync() {
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_refreshRequested = true;
    }
    m_cv.notify_one();
}

void BrightnessController::WorkerLoop() {
    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    WmiBrightnessSession wmi;
    std::vector<DdcMonitorSlot> ddcSlots;
    bool useWmi = false;
    int wmiPct = 50;

    auto enumerateAll = [&]() {
        // 并行枚举笔记本内置 eDP（WMI）+ 所有外接显示器（DDC/CI），彻底支持笔记本外接多屏独立/联动调亮
        useWmi = wmi.Init(wmiPct);
        EnumAllDdcMonitors(ddcSlots);

        std::vector<DisplayBrightnessInfo> list;
        if (useWmi) {
            list.push_back(DisplayBrightnessInfo{ L"内置显示器", true, wmiPct });
        }
        for (const auto& s : ddcSlots) {
            list.push_back(DisplayBrightnessInfo{ s.name, false, s.currentPct });
        }

        const bool supported = !list.empty();
        if (supported) {
            m_currentPercent.store(list[0].percent, std::memory_order_release);
        }
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            m_displays = std::move(list);
        }
        m_supported.store(supported, std::memory_order_release);
        if (m_notifyHwnd && !m_stop.load(std::memory_order_acquire) && IsWindow(m_notifyHwnd)) {
            PostMessageW(m_notifyHwnd, m_notifyMsg, 0, 0);
        }
    };

    enumerateAll();

    while (!m_stop.load(std::memory_order_acquire)) {
        std::unique_lock<std::mutex> lock(m_mtx);
        m_cv.wait(lock, [this]() {
            return m_stop.load(std::memory_order_acquire) ||
                   m_refreshRequested ||
                   m_pendingAllPercent >= 0 ||
                   (m_pendingSingleIndex >= 0 && m_pendingSinglePercent >= 0);
        });
        if (m_stop.load(std::memory_order_acquire)) {
            break;
        }
        const auto throttleMs = ddcSlots.empty() ? std::chrono::milliseconds(16) : std::chrono::milliseconds(35);
        m_cv.wait_for(lock, throttleMs, [this]() {
            return m_stop.load(std::memory_order_acquire) || m_refreshRequested;
        });
        if (m_stop.load(std::memory_order_acquire)) {
            break;
        }

        const bool doRefresh = m_refreshRequested;
        m_refreshRequested = false;
        const int targetAll = m_pendingAllPercent;
        m_pendingAllPercent = -1;
        const int singleIdx = m_pendingSingleIndex;
        const int singlePct = m_pendingSinglePercent;
        m_pendingSingleIndex = -1;
        m_pendingSinglePercent = -1;
        lock.unlock();

        if (doRefresh) {
            enumerateAll();
        }
        if (targetAll >= 0) {
            if (useWmi) {
                wmi.SetBrightness(targetAll);
                wmiPct = targetAll;
            }
            for (auto& s : ddcSlots) {
                const DWORD val = s.minB + static_cast<DWORD>(targetAll) * (s.maxB - s.minB) / 100;
                SetMonitorBrightness(s.pm.hPhysicalMonitor, val);
                s.currentPct = targetAll;
            }
        } else if (singleIdx >= 0 && singlePct >= 0) {
            if (useWmi && singleIdx == 0) {
                wmi.SetBrightness(singlePct);
                wmiPct = singlePct;
            } else {
                const int ddcIdx = useWmi ? (singleIdx - 1) : singleIdx;
                if (ddcIdx >= 0 && static_cast<size_t>(ddcIdx) < ddcSlots.size()) {
                    auto& s = ddcSlots[static_cast<size_t>(ddcIdx)];
                    const DWORD val = s.minB + static_cast<DWORD>(singlePct) * (s.maxB - s.minB) / 100;
                    SetMonitorBrightness(s.pm.hPhysicalMonitor, val);
                    s.currentPct = singlePct;
                }
            }
        }
    }

    for (auto& s : ddcSlots) {
        DestroyPhysicalMonitor(s.pm.hPhysicalMonitor);
    }
    ddcSlots.clear();
    wmi.Reset();
    if (SUCCEEDED(hrCom)) {
        CoUninitialize();
    }
}

} // namespace lg
