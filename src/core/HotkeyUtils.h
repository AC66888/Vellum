#pragma once

#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cwctype>
#include <sstream>
#include <string>

#include "core/ConfigManager.h"

namespace lg {

inline std::string TrimLowerHotkeyAscii(std::string s) {
    auto isSp = [](unsigned char c) { return std::isspace(c) != 0; };
    while (!s.empty() && isSp(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && isSp(static_cast<unsigned char>(s.back()))) s.pop_back();
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

inline bool ParseHotkeySpec(const std::string& spec, UINT& outMods, UINT& outVk) {
    outMods = MOD_NOREPEAT;
    outVk = 0;
    const std::string clean = TrimLowerHotkeyAscii(spec);
    if (clean.empty() || clean == "off" || clean == "none") {
        return false;
    }

    std::stringstream ss(clean);
    std::string tok;
    UINT mods = 0;
    UINT vk = 0;
    while (std::getline(ss, tok, '+')) {
        tok = TrimLowerHotkeyAscii(tok);
        if (tok.empty()) continue;
        if (tok == "ctrl" || tok == "control") {
            mods |= MOD_CONTROL;
        } else if (tok == "alt") {
            mods |= MOD_ALT;
        } else if (tok == "shift") {
            mods |= MOD_SHIFT;
        } else if (tok == "win" || tok == "meta" || tok == "super") {
            mods |= MOD_WIN;
        } else if (tok.size() == 1 && ((tok[0] >= 'a' && tok[0] <= 'z') || (tok[0] >= '0' && tok[0] <= '9'))) {
            vk = static_cast<UINT>(std::toupper(static_cast<unsigned char>(tok[0])));
        } else if (tok == "space") {
            vk = VK_SPACE;
        } else if (tok == "insert" || tok == "ins") {
            vk = VK_INSERT;
        } else if (tok == "delete" || tok == "del") {
            vk = VK_DELETE;
        } else if (tok == "tab") {
            vk = VK_TAB;
        } else if (tok == "home") {
            vk = VK_HOME;
        } else if (tok == "end") {
            vk = VK_END;
        } else if (tok == "pgup" || tok == "pageup") {
            vk = VK_PRIOR;
        } else if (tok == "pgdn" || tok == "pagedown") {
            vk = VK_NEXT;
        } else if (tok == "up") {
            vk = VK_UP;
        } else if (tok == "down") {
            vk = VK_DOWN;
        } else if (tok == "left") {
            vk = VK_LEFT;
        } else if (tok == "right") {
            vk = VK_RIGHT;
        } else if (tok == "plus" || tok == "equal" || tok == "=") {
            vk = VK_OEM_PLUS;
        } else if (tok == "minus" || tok == "-") {
            vk = VK_OEM_MINUS;
        } else if (tok == "[") {
            vk = VK_OEM_4;
        } else if (tok == "]") {
            vk = VK_OEM_6;
        } else if (tok == "`" || tok == "tilde") {
            vk = VK_OEM_3;
        } else if (tok.size() >= 2 && tok[0] == 'f') {
            const int fn = std::atoi(tok.c_str() + 1);
            if (fn >= 1 && fn <= 12) {
                vk = static_cast<UINT>(VK_F1 + (fn - 1));
            }
        }
    }

    if (mods == 0 || vk == 0) {
        return false;
    }
    outMods = mods | MOD_NOREPEAT;
    outVk = vk;
    return true;
}

inline std::wstring FormatHotkeyLabel(const std::string& spec) {
    const std::string clean = TrimLowerHotkeyAscii(spec);
    if (clean.empty() || clean == "off" || clean == "none") {
        return {};
    }
    std::stringstream ss(clean);
    std::string tok;
    std::wstring out;
    while (std::getline(ss, tok, '+')) {
        tok = TrimLowerHotkeyAscii(tok);
        if (tok.empty()) continue;
        if (!out.empty()) out += L"+";
        if (tok == "ctrl" || tok == "control") out += L"Ctrl";
        else if (tok == "alt") out += L"Alt";
        else if (tok == "shift") out += L"Shift";
        else if (tok == "win" || tok == "meta" || tok == "super") out += L"Win";
        else if (tok == "space") out += L"Space";
        else if (tok == "insert" || tok == "ins") out += L"Ins";
        else if (tok == "delete" || tok == "del") out += L"Del";
        else if (tok == "plus" || tok == "=") out += L"+";
        else if (tok == "minus" || tok == "-") out += L"-";
        else {
            std::wstring w = ConfigManager::Utf8ToWide(tok);
            if (!w.empty()) {
                w[0] = static_cast<wchar_t>(std::towupper(w[0]));
            }
            out += w;
        }
    }
    return out;
}

} // namespace lg
