#include "modules/control_center/NetworkHelper.h"
#include "core/ConfigManager.h"

#include <winsock2.h>
#include <ws2ipdef.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <powrprof.h>
#include <wlanapi.h>
#include <shellapi.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Radios.h>
#include <algorithm>
#include <set>

#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "powrprof.lib")

namespace lg {

namespace {

bool IsEthernetConnectedNow() {
    PMIB_IF_TABLE2 table = nullptr;
    if (GetIfTable2(&table) != NO_ERROR || !table) {
        return false;
    }
    bool connected = false;
    for (ULONG i = 0; i < table->NumEntries; ++i) {
        const auto& row = table->Table[i];
        if (row.Type == IF_TYPE_ETHERNET_CSMACD &&
            row.OperStatus == IfOperStatusUp &&
            row.InterfaceAndOperStatusFlags.HardwareInterface &&
            !row.InterfaceAndOperStatusFlags.FilterInterface) {
            connected = true;
            break;
        }
    }
    FreeMibTable(table);
    return connected;
}

void QueryBluetoothRadioState(bool& outSupported, bool& outOn) {
    outSupported = false;
    outOn = false;
    try {
        auto radios = winrt::Windows::Devices::Radios::Radio::GetRadiosAsync().get();
        for (const auto& r : radios) {
            if (r.Kind() == winrt::Windows::Devices::Radios::RadioKind::Bluetooth) {
                outSupported = true;
                outOn = (r.State() == winrt::Windows::Devices::Radios::RadioState::On);
                break;
            }
        }
    } catch (...) {
    }
}

// Windows 10/11 标准电源性能覆盖 GUID（节能 / 平衡 / 高性能）
constexpr GUID kPowerOverlaySaver = { 0x961cc777, 0x2547, 0x4f9d, { 0x81, 0x74, 0x7d, 0x86, 0x18, 0x1b, 0x8a, 0x7a } };
constexpr GUID kPowerOverlayBalanced = { 0x00000000, 0x0000, 0x0000, { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 } };
constexpr GUID kPowerOverlayPerf = { 0xded574b5, 0x45a0, 0x4f42, { 0x87, 0x37, 0x46, 0x34, 0x5c, 0x09, 0xc2, 0x38 } };

using PowerGetActualOverlaySchemeFn = DWORD(WINAPI*)(GUID*);
using PowerSetActiveOverlaySchemeFn = DWORD(WINAPI*)(GUID);

} // namespace

WifiStatusInfo NetworkHelper::QueryCurrentWifi() {
    WifiStatusInfo info;
    info.ethernetConnected = IsEthernetConnectedNow();
    QueryBluetoothRadioState(info.bluetoothSupported, info.bluetoothOn);

    DWORD negotiated = 0;
    HANDLE hClient = nullptr;
    if (WlanOpenHandle(2, nullptr, &negotiated, &hClient) != ERROR_SUCCESS || !hClient) {
        return info;
    }

    PWLAN_INTERFACE_INFO_LIST ifaceList = nullptr;
    if (WlanEnumInterfaces(hClient, nullptr, &ifaceList) == ERROR_SUCCESS && ifaceList) {
        if (ifaceList->dwNumberOfItems > 0) {
            info.hasAdapter = true;
        }
        for (DWORD i = 0; i < ifaceList->dwNumberOfItems; ++i) {
            const auto& iface = ifaceList->InterfaceInfo[i];
            if (iface.isState == wlan_interface_state_connected) {
                PWLAN_CONNECTION_ATTRIBUTES connAttr = nullptr;
                DWORD dataSize = 0;
                WLAN_OPCODE_VALUE_TYPE opType = wlan_opcode_value_type_invalid;
                if (WlanQueryInterface(
                        hClient,
                        &iface.InterfaceGuid,
                        wlan_intf_opcode_current_connection,
                        nullptr,
                        &dataSize,
                        reinterpret_cast<PVOID*>(&connAttr),
                        &opType) == ERROR_SUCCESS && connAttr) {
                    const auto& ssid = connAttr->wlanAssociationAttributes.dot11Ssid;
                    std::string utf8(reinterpret_cast<const char*>(ssid.ucSSID), ssid.uSSIDLength);
                    info.connected = true;
                    info.ssid = ConfigManager::Utf8ToWide(utf8);
                    info.signalQuality = static_cast<int>(connAttr->wlanAssociationAttributes.wlanSignalQuality);
                    WlanFreeMemory(connAttr);
                    break;
                }
            }
        }
        WlanFreeMemory(ifaceList);
    }

    WlanCloseHandle(hClient, nullptr);
    return info;
}

std::vector<WifiNetworkItem> NetworkHelper::QueryAvailableWifiNetworks() {
    std::vector<WifiNetworkItem> out;
    DWORD negotiated = 0;
    HANDLE hClient = nullptr;
    if (WlanOpenHandle(2, nullptr, &negotiated, &hClient) != ERROR_SUCCESS || !hClient) {
        return out;
    }

    PWLAN_INTERFACE_INFO_LIST ifaceList = nullptr;
    if (WlanEnumInterfaces(hClient, nullptr, &ifaceList) == ERROR_SUCCESS && ifaceList && ifaceList->dwNumberOfItems > 0) {
        const GUID guid = ifaceList->InterfaceInfo[0].InterfaceGuid;
        PWLAN_AVAILABLE_NETWORK_LIST netList = nullptr;
        if (WlanGetAvailableNetworkList(hClient, &guid, 0, nullptr, &netList) == ERROR_SUCCESS && netList) {
            std::set<std::wstring> seen;
            for (DWORD i = 0; i < netList->dwNumberOfItems; ++i) {
                const auto& net = netList->Network[i];
                if (net.dot11Ssid.uSSIDLength == 0) continue;
                std::string utf8(reinterpret_cast<const char*>(net.dot11Ssid.ucSSID), net.dot11Ssid.uSSIDLength);
                std::wstring ssid = ConfigManager::Utf8ToWide(utf8);
                if (ssid.empty() || !seen.insert(ssid).second) continue;

                WifiNetworkItem item;
                item.ssid = std::move(ssid);
                item.signalQuality = static_cast<int>(net.wlanSignalQuality);
                item.connected = (net.dwFlags & WLAN_AVAILABLE_NETWORK_CONNECTED) != 0;
                item.hasProfile = (net.dwFlags & WLAN_AVAILABLE_NETWORK_HAS_PROFILE) != 0;
                out.push_back(std::move(item));
            }
            WlanFreeMemory(netList);
        }
        WlanFreeMemory(ifaceList);
    }
    WlanCloseHandle(hClient, nullptr);

    std::sort(out.begin(), out.end(), [](const WifiNetworkItem& a, const WifiNetworkItem& b) {
        if (a.connected != b.connected) return a.connected;
        if (a.hasProfile != b.hasProfile) return a.hasProfile;
        return a.signalQuality > b.signalQuality;
    });
    if (out.size() > 8) {
        out.resize(8);
    }
    return out;
}

bool NetworkHelper::ConnectSavedWifi(const std::wstring& ssid) {
    if (ssid.empty()) return false;
    DWORD negotiated = 0;
    HANDLE hClient = nullptr;
    if (WlanOpenHandle(2, nullptr, &negotiated, &hClient) != ERROR_SUCCESS || !hClient) {
        return false;
    }
    bool ok = false;
    PWLAN_INTERFACE_INFO_LIST ifaceList = nullptr;
    if (WlanEnumInterfaces(hClient, nullptr, &ifaceList) == ERROR_SUCCESS && ifaceList && ifaceList->dwNumberOfItems > 0) {
        const GUID guid = ifaceList->InterfaceInfo[0].InterfaceGuid;
        WLAN_CONNECTION_PARAMETERS params{};
        params.wlanConnectionMode = wlan_connection_mode_profile;
        params.strProfile = ssid.c_str();
        params.dot11BssType = dot11_BSS_type_any;
        ok = (WlanConnect(hClient, &guid, &params, nullptr) == ERROR_SUCCESS);
        WlanFreeMemory(ifaceList);
    }
    WlanCloseHandle(hClient, nullptr);
    return ok;
}

bool NetworkHelper::DisconnectWifi() {
    DWORD negotiated = 0;
    HANDLE hClient = nullptr;
    if (WlanOpenHandle(2, nullptr, &negotiated, &hClient) != ERROR_SUCCESS || !hClient) {
        return false;
    }
    bool ok = false;
    PWLAN_INTERFACE_INFO_LIST ifaceList = nullptr;
    if (WlanEnumInterfaces(hClient, nullptr, &ifaceList) == ERROR_SUCCESS && ifaceList && ifaceList->dwNumberOfItems > 0) {
        ok = (WlanDisconnect(hClient, &ifaceList->InterfaceInfo[0].InterfaceGuid, nullptr) == ERROR_SUCCESS);
        WlanFreeMemory(ifaceList);
    }
    WlanCloseHandle(hClient, nullptr);
    return ok;
}

bool NetworkHelper::ToggleBluetoothRadio() {
    try {
        auto radios = winrt::Windows::Devices::Radios::Radio::GetRadiosAsync().get();
        for (const auto& r : radios) {
            if (r.Kind() == winrt::Windows::Devices::Radios::RadioKind::Bluetooth) {
                const auto next = (r.State() == winrt::Windows::Devices::Radios::RadioState::On)
                    ? winrt::Windows::Devices::Radios::RadioState::Off
                    : winrt::Windows::Devices::Radios::RadioState::On;
                auto res = r.SetStateAsync(next).get();
                return res == winrt::Windows::Devices::Radios::RadioAccessStatus::Allowed;
            }
        }
    } catch (...) {
    }
    return false;
}

int NetworkHelper::QueryPowerOverlayMode() {
    HMODULE mod = LoadLibraryW(L"powrprof.dll");
    if (!mod) return 1;
    auto fn = reinterpret_cast<PowerGetActualOverlaySchemeFn>(GetProcAddress(mod, "PowerGetActualOverlayScheme"));
    int mode = 1;
    if (fn) {
        GUID g{};
        if (fn(&g) == ERROR_SUCCESS) {
            if (IsEqualGUID(g, kPowerOverlaySaver)) mode = 0;
            else if (IsEqualGUID(g, kPowerOverlayPerf)) mode = 2;
            else mode = 1;
        }
    }
    FreeLibrary(mod);
    return mode;
}

bool NetworkHelper::SetPowerOverlayMode(int mode) {
    HMODULE mod = LoadLibraryW(L"powrprof.dll");
    if (!mod) return false;
    auto fn = reinterpret_cast<PowerSetActiveOverlaySchemeFn>(GetProcAddress(mod, "PowerSetActiveOverlayScheme"));
    bool ok = false;
    if (fn) {
        const GUID target = (mode <= 0) ? kPowerOverlaySaver : (mode >= 2 ? kPowerOverlayPerf : kPowerOverlayBalanced);
        ok = (fn(target) == ERROR_SUCCESS);
    }
    FreeLibrary(mod);
    return ok;
}

void NetworkHelper::OpenWifiSettings() {
    ShellExecuteW(nullptr, L"open", L"ms-settings:network-wifi", nullptr, nullptr, SW_SHOWNORMAL);
}

void NetworkHelper::OpenBluetoothSettings() {
    ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL);
}

} // namespace lg
