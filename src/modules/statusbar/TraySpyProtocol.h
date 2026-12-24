#pragma once

#include <windows.h>
#include <cstdint>

namespace lg {

constexpr wchar_t kTraySpyMapName[] = L"Local\\LiquidGlass_TraySpy_SharedMem_v2";
constexpr wchar_t kTrayRelayMsgName[] = L"LiquidGlass_TrayRelay_v1";
constexpr uint32_t kTraySpyMagic = 0x4C475432u; // 'LGT2'
constexpr uint32_t kTraySpyMaxItems = 48;
constexpr uint32_t kTrayIconSize = 32;
constexpr uint32_t kTrayIconBytes = kTrayIconSize * kTrayIconSize * 4;

struct TrayRelayCmd {
    uint64_t targetHwnd = 0;
    uint32_t uID = 0;
    uint32_t uCallbackMessage = 0;
    uint32_t uVersion = 0;
    uint32_t pid = 0;
    uint32_t mouseMsg = 0;
    int32_t screenX = 0;
    int32_t screenY = 0;
};

struct TraySpyRecord {
    uint64_t hwnd = 0;
    uint32_t uID = 0;
    uint32_t uCallbackMessage = 0;
    uint32_t uVersion = 0;
    uint32_t pid = 0;
    GUID guidItem{};
    uint32_t flags = 0;
    wchar_t szTip[128]{};
    uint8_t active = 0;
    uint8_t hasIconPixels = 0;
    uint32_t iconGen = 0;
    uint64_t lastIconChangeMs = 0;
    uint32_t iconChangeBurst = 0;
    uint8_t iconBgra[kTrayIconBytes]{}; // 32x32 预乘 BGRA 像素（禁止跨进程传裸 HICON）
};

struct TraySpySharedMem {
    uint32_t magic = 0;
    uint32_t seq = 0;
    uint32_t count = 0;
    uint64_t lastFlashHwnd = 0;
    uint64_t lastFlashMs = 0;
    uint32_t lastFlashSeq = 0;
    TrayRelayCmd relay{};
    TraySpyRecord items[kTraySpyMaxItems]{};
};

} // namespace lg
