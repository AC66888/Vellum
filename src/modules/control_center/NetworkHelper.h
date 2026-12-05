#pragma once

#include <string>

namespace lg {

struct WifiStatusInfo {
    bool hasAdapter = false;
    bool connected = false;
    std::wstring ssid;
    int signalQuality = 0;
};

class NetworkHelper {
public:
    static WifiStatusInfo QueryCurrentWifi();
    static void OpenWifiSettings();
    static void OpenBluetoothSettings();
};

} // namespace lg
