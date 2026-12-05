#include "modules/control_center/NetworkHelper.h"
#include "core/ConfigManager.h"

#include <windows.h>
#include <wlanapi.h>
#include <shellapi.h>

namespace lg {

WifiStatusInfo NetworkHelper::QueryCurrentWifi() {
    WifiStatusInfo info;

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

void NetworkHelper::OpenWifiSettings() {
    ShellExecuteW(nullptr, L"open", L"ms-settings:network-wifi", nullptr, nullptr, SW_SHOWNORMAL);
}

void NetworkHelper::OpenBluetoothSettings() {
    ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL);
}

} // namespace lg
