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

// WMI root\wmi 内置屏（笔记本 eDP 面板，如拯救者 Y9000P）亮度会话
struct WmiBrightnessSession {
    ComPtr<IWbemServices> svc;
    ComPtr<IWbemClassObject> methodInParamDef;
    std::wstring instanceRelPath;
    bool ready = false;

    bool Init(int& outCurrentPct) {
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
            svc.Get(),
            RPC_C_AUTHN_WINNT,
            RPC_C_AUTHZ_NONE,
            nullptr,
            RPC_C_AUTHN_LEVEL_CALL,
            RPC_C_IMP_LEVEL_IMPERSONATE,
            nullptr,
            EOAC_NONE);

        // 读取当前亮度（WmiMonitorBrightness）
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

        // 获取 WmiMonitorBrightnessMethods 实例路径与 WmiSetBrightness 入参模板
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

} // namespace

BrightnessController::~BrightnessController() {
    Shutdown();
}

void BrightnessController::Initialize(HWND notifyHwnd, UINT notifyMsg) {
    Shutdown();
    m_notifyHwnd = notifyHwnd;
    m_notifyMsg = notifyMsg;
    m_stop.store(false, std::memory_order_release);
    m_supported.store(false, std::memory_order_release);
    m_pendingPercent.store(-1, std::memory_order_release);

    m_worker = std::thread(&BrightnessController::WorkerLoop, this);
}

void BrightnessController::Shutdown() {
    m_stop.store(true, std::memory_order_release);
    m_cv.notify_all();
    if (m_worker.joinable()) {
        m_worker.join();
    }
    m_notifyHwnd = nullptr;
}

void BrightnessController::SetBrightnessAsync(int percent) {
    percent = std::clamp(percent, 0, 100);
    m_currentPercent.store(percent, std::memory_order_release);
    if (!m_supported.load(std::memory_order_acquire)) {
        return;
    }
    m_pendingPercent.store(percent, std::memory_order_release);
    m_cv.notify_one();
}

void BrightnessController::WorkerLoop() {
    const HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    // 1. 优先初始化 WMI root\wmi（完美兼容笔记本内置 eDP 面板，丝滑无延迟）
    WmiBrightnessSession wmi;
    int initPct = 50;
    const bool useWmi = wmi.Init(initPct);

    // 2. 若无内置屏 WMI 实例，回退到外接显示器 DDC/CI（dxva2.lib）
    std::vector<PHYSICAL_MONITOR> monitors;
    DWORD minB = 0;
    DWORD curB = 50;
    DWORD maxB = 100;
    bool useDdc = false;

    if (useWmi) {
        m_currentPercent.store(initPct, std::memory_order_release);
    } else {
        HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
        DWORD count = 0;
        if (GetNumberOfPhysicalMonitorsFromHMONITOR(hMon, &count) && count > 0) {
            monitors.resize(count);
            if (!GetPhysicalMonitorsFromHMONITOR(hMon, count, monitors.data())) {
                monitors.clear();
            }
        }
        if (!monitors.empty() && GetMonitorBrightness(monitors[0].hPhysicalMonitor, &minB, &curB, &maxB) && maxB > minB) {
            useDdc = true;
            int pct = static_cast<int>((curB - minB) * 100 / (maxB - minB));
            m_currentPercent.store(std::clamp(pct, 0, 100), std::memory_order_release);
        }
    }

    const bool supported = useWmi || useDdc;
    m_supported.store(supported, std::memory_order_release);
    if (m_notifyHwnd && !m_stop.load(std::memory_order_acquire)) {
        PostMessageW(m_notifyHwnd, m_notifyMsg, 0, 0);
    }

    const auto throttleMs = useWmi ? std::chrono::milliseconds(16) : std::chrono::milliseconds(40);
    while (supported && !m_stop.load(std::memory_order_acquire)) {
        std::unique_lock<std::mutex> lock(m_mtx);
        m_cv.wait(lock, [this]() {
            return m_stop.load(std::memory_order_acquire) ||
                   m_pendingPercent.load(std::memory_order_acquire) >= 0;
        });
        if (m_stop.load(std::memory_order_acquire)) {
            break;
        }
        m_cv.wait_for(lock, throttleMs, [this]() {
            return m_stop.load(std::memory_order_acquire);
        });
        if (m_stop.load(std::memory_order_acquire)) {
            break;
        }

        int targetPct = m_pendingPercent.exchange(-1, std::memory_order_acq_rel);
        lock.unlock();

        if (targetPct >= 0) {
            if (useWmi) {
                wmi.SetBrightness(targetPct);
            } else if (useDdc) {
                DWORD val = minB + static_cast<DWORD>(targetPct) * (maxB - minB) / 100;
                for (const auto& m : monitors) {
                    SetMonitorBrightness(m.hPhysicalMonitor, val);
                }
            }
        }
    }

    if (!monitors.empty()) {
        DestroyPhysicalMonitors(static_cast<DWORD>(monitors.size()), monitors.data());
    }
    wmi.methodInParamDef.Reset();
    wmi.svc.Reset();
    if (SUCCEEDED(hrCom)) {
        CoUninitialize();
    }
}

} // namespace lg
