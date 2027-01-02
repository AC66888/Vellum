#pragma once

#include <string>
#include <vector>

namespace lg {

struct WifiNetworkItem {
    std::wstring ssid;
    int signalQuality = 0;
    bool connected = false;
    bool hasProfile = false;
};

struct WifiStatusInfo {
    bool hasAdapter = false;
    bool connected = false;
    bool ethernetConnected = false;
    std::wstring ssid;
    int signalQuality = 0;
    bool bluetoothSupported = false;
    bool bluetoothOn = false;
};

class NetworkHelper {
public:
    static WifiStatusInfo QueryCurrentWifi();
    static std::vector<WifiNetworkItem> QueryAvailableWifiNetworks();
    static bool ConnectSavedWifi(const std::wstring& ssid);
    static bool DisconnectWifi();
    static bool ToggleBluetoothRadio();
    // 电源性能模式：0=节能, 1=平衡, 2=高性能
    static int QueryPowerOverlayMode();
    static bool SetPowerOverlayMode(int mode);
    static void OpenWifiSettings();
    static void OpenBluetoothSettings();
};

} // namespace lg
