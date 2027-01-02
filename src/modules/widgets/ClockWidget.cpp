#include "modules/widgets/ClockWidget.h"
#include "core/AppContext.h"
#include "core/AppPaths.h"
#include "core/WorkerPool.h"
#include "core/ConfigManager.h"

#include <winhttp.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <vector>

namespace lg {

namespace {

std::wstring TrimWide(const std::wstring& s) {
    size_t start = 0;
    while (start < s.size() && std::iswspace(s[start])) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::iswspace(s[end - 1])) {
        --end;
    }
    return s.substr(start, end - start);
}

std::wstring UrlEncodeWide(const std::wstring& text) {
    std::string utf8 = ConfigManager::WideToUtf8(text);
    static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
    std::wstring out;
    out.reserve(utf8.size() * 3);
    for (unsigned char c : utf8) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<wchar_t>(c));
        } else if (c == ' ') {
            out.push_back(L'+');
        } else {
            out.push_back(L'%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::string HttpsGet(const wchar_t* host, const std::wstring& pathAndQuery, int timeoutMs = 8000) {
    auto tryWithAccess = [&](DWORD accessType) -> std::string {
        std::string body;
        HINTERNET hSession = WinHttpOpen(L"Vellum/1.2 (Windows; DesktopWidget)", accessType, nullptr, nullptr, 0);
        if (!hSession) {
            return body;
        }
        WinHttpSetTimeouts(hSession, timeoutMs, timeoutMs, timeoutMs, timeoutMs);
        HINTERNET hConnect = WinHttpConnect(hSession, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
        if (hConnect) {
            HINTERNET hRequest = WinHttpOpenRequest(
                hConnect, L"GET", pathAndQuery.c_str(), nullptr,
                WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
            if (hRequest) {
                const wchar_t* extraHeaders = L"Accept: application/json\r\nAccept-Language: zh-CN,zh;q=0.9\r\n";
                if (WinHttpSendRequest(hRequest, extraHeaders, static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                    WinHttpReceiveResponse(hRequest, nullptr)) {
                    DWORD statusCode = 0;
                    DWORD statusSize = sizeof(statusCode);
                    WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                        WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);
                    if (statusCode == 200) {
                        DWORD avail = 0;
                        while (WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0 && body.size() < 131072) {
                            size_t oldSize = body.size();
                            body.resize(oldSize + avail);
                            DWORD read = 0;
                            if (!WinHttpReadData(hRequest, body.data() + oldSize, avail, &read) || read == 0) {
                                body.resize(oldSize);
                                break;
                            }
                            body.resize(oldSize + read);
                        }
                    }
                }
                WinHttpCloseHandle(hRequest);
            }
            WinHttpCloseHandle(hConnect);
        }
        WinHttpCloseHandle(hSession);
        return body;
    };

    // 优先 AUTOMATIC_PROXY（自动兼容 Clash Verge 等系统代理），失败则回退 DEFAULT_PROXY
    std::string res = tryWithAccess(WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY);
    if (res.empty()) {
        res = tryWithAccess(WINHTTP_ACCESS_TYPE_DEFAULT_PROXY);
    }
    return res;
}

struct GeoCandidate {
    std::wstring shortLabel;   // 卡片显示名，如 "皇姑区" 或 "海淀区"
    std::wstring fullLabel;    // 列表完整名，如 "皇姑区 · 沈阳市 · 辽宁省"
    double lat = 0.0;
    double lon = 0.0;
};

std::vector<GeoCandidate> SearchDistrictsOnline(const std::wstring& query) {
    std::vector<GeoCandidate> results;
    std::wstring trimmed = TrimWide(query);
    if (trimmed.empty()) {
        return results;
    }

    const std::wstring path = L"/search?q=" + UrlEncodeWide(trimmed) +
                              L"&format=json&limit=10&accept-language=zh-CN&addressdetails=1";
    const std::string body = HttpsGet(L"nominatim.openstreetmap.org", path, 6000);
    if (body.empty()) {
        return results;
    }

    try {
        auto arr = nlohmann::json::parse(body);
        if (!arr.is_array()) {
            return results;
        }
        for (const auto& item : arr) {
            const std::string latStr = item.value("lat", "");
            const std::string lonStr = item.value("lon", "");
            if (latStr.empty() || lonStr.empty()) {
                continue;
            }
            GeoCandidate cand;
            try {
                cand.lat = std::stod(latStr);
                cand.lon = std::stod(lonStr);
            } catch (...) {
                continue;
            }

            std::wstring district, city, state, country;
            if (item.contains("address") && item["address"].is_object()) {
                const auto& addr = item["address"];
                auto pickFirst = [&](std::initializer_list<const char*> keys) -> std::wstring {
                    for (const char* k : keys) {
                        if (addr.contains(k) && addr[k].is_string()) {
                            std::string v = addr[k].get<std::string>();
                            if (!v.empty()) {
                                return ConfigManager::Utf8ToWide(v);
                            }
                        }
                    }
                    return {};
                };
                district = pickFirst({ "suburb", "city_district", "district", "county", "town", "village" });
                city = pickFirst({ "city", "municipality", "prefecture", "state_district" });
                state = pickFirst({ "state", "province", "region" });
                country = pickFirst({ "country" });
            }

            std::wstring itemName = ConfigManager::Utf8ToWide(item.value("name", ""));
            if (!district.empty()) {
                cand.shortLabel = district;
            } else if (!itemName.empty()) {
                cand.shortLabel = itemName;
            } else if (!city.empty()) {
                cand.shortLabel = city;
            } else {
                cand.shortLabel = trimmed;
            }

            // 拼接清晰层级：区/县 · 市 · 省（去重）
            std::vector<std::wstring> parts;
            auto addPart = [&](const std::wstring& p) {
                if (p.empty()) return;
                for (const auto& exist : parts) {
                    if (exist == p) return;
                }
                parts.push_back(p);
            };
            addPart(cand.shortLabel);
            addPart(city);
            addPart(state);
            if (parts.size() < 2) {
                addPart(country);
            }
            for (size_t i = 0; i < parts.size(); ++i) {
                if (i > 0) cand.fullLabel += L" · ";
                cand.fullLabel += parts[i];
            }
            if (cand.fullLabel.empty()) {
                cand.fullLabel = ConfigManager::Utf8ToWide(item.value("display_name", ""));
            }

            // 去重相同显示名
            bool dup = false;
            for (const auto& r : results) {
                if (r.fullLabel == cand.fullLabel) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                results.push_back(std::move(cand));
            }
        }
    } catch (...) {
    }
    // 兜底引擎：若 Nominatim 偶发无结果，自动回退 Photon (OSM) 检索
    if (results.empty()) {
        const std::wstring pPath = L"/api/?q=" + UrlEncodeWide(trimmed) + L"&limit=8";
        const std::string pBody = HttpsGet(L"photon.komoot.io", pPath, 7000);
        if (!pBody.empty()) {
            try {
                auto j = nlohmann::json::parse(pBody);
                if (j.contains("features") && j["features"].is_array()) {
                    for (const auto& f : j["features"]) {
                        if (!f.contains("geometry") || !f.contains("properties")) continue;
                        const auto& coords = f["geometry"]["coordinates"];
                        if (!coords.is_array() || coords.size() < 2) continue;
                        const auto& props = f["properties"];
                        GeoCandidate cand;
                        cand.lon = coords[0].get<double>();
                        cand.lat = coords[1].get<double>();
                        std::wstring name = ConfigManager::Utf8ToWide(props.value("name", ""));
                        std::wstring district = ConfigManager::Utf8ToWide(props.value("district", ""));
                        std::wstring city = ConfigManager::Utf8ToWide(props.value("city", ""));
                        std::wstring state = ConfigManager::Utf8ToWide(props.value("state", ""));
                        cand.shortLabel = !district.empty() ? district : (!name.empty() ? name : city);
                        if (cand.shortLabel.empty()) cand.shortLabel = trimmed;
                        std::vector<std::wstring> parts;
                        auto addP = [&](const std::wstring& p) {
                            if (p.empty()) return;
                            for (const auto& e : parts) if (e == p) return;
                            parts.push_back(p);
                        };
                        addP(name);
                        addP(district);
                        addP(city);
                        addP(state);
                        for (size_t i = 0; i < parts.size(); ++i) {
                            if (i > 0) cand.fullLabel += L" · ";
                            cand.fullLabel += parts[i];
                        }
                        if (!cand.fullLabel.empty()) {
                            results.push_back(std::move(cand));
                        }
                    }
                }
            } catch (...) {
            }
        }
    }

    return results;
}

// 高 DPI 自适应全国省市区县实时搜索对话框
struct DistrictSearchState {
    std::wstring selectedName;
    double selectedLat = 0.0;
    double selectedLon = 0.0;
    bool useAutoLocate = false;
    bool accepted = false;
    bool done = false;

    HWND dlgHwnd = nullptr;
    HWND editHwnd = nullptr;
    HWND listHwnd = nullptr;
    HWND statusHwnd = nullptr;
    HFONT font = nullptr;
    HFONT boldFont = nullptr;
    float dpiScale = 1.0f;

    std::atomic<bool> alive{ true };
    std::mutex mtx;
    std::vector<GeoCandidate> candidates;
};

static constexpr UINT kMsgSearchDone = WM_APP + 240;
static constexpr int kIdEditQuery = 101;
static constexpr int kIdBtnSearch = 102;
static constexpr int kIdListResults = 103;
static constexpr int kIdBtnAuto = 104;

void TriggerAsyncSearch(const std::shared_ptr<DistrictSearchState>& st) {
    if (!st || !st->editHwnd || !st->dlgHwnd) {
        return;
    }
    wchar_t buf[128]{};
    GetWindowTextW(st->editHwnd, buf, 128);
    std::wstring q = TrimWide(buf);
    if (q.empty()) {
        if (st->statusHwnd) {
            SetWindowTextW(st->statusHwnd, L"请输入任意省、市、区、县名称后点击搜索");
        }
        return;
    }
    if (st->statusHwnd) {
        SetWindowTextW(st->statusHwnd, L"正在检索精确区县坐标...");
    }
    HWND dlg = st->dlgHwnd;
    WorkerPool::Instance().Post([st, q, dlg]() {
        auto res = SearchDistrictsOnline(q);
        if (!st->alive.load(std::memory_order_acquire)) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(st->mtx);
            st->candidates = std::move(res);
        }
        if (IsWindow(dlg)) {
            PostMessageW(dlg, kMsgSearchDone, 0, 0);
        }
    });
}

LRESULT CALLBACK DistrictSearchWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* holder = reinterpret_cast<std::shared_ptr<DistrictSearchState>*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    std::shared_ptr<DistrictSearchState> st = holder ? *holder : nullptr;
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        holder = static_cast<std::shared_ptr<DistrictSearchState>*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(holder));
        st = holder ? *holder : nullptr;
        if (st) {
            st->dlgHwnd = hwnd;
            auto S = [&](int dip) { return static_cast<int>(std::lround(dip * st->dpiScale)); };
            st->font = CreateFontW(-S(13), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
            st->boldFont = CreateFontW(-S(13), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                       CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

            HWND hTip = CreateWindowExW(
                0, L"STATIC", L"搜索任意省 / 市 / 区 / 县（如：皇姑区、海淀区、浦东新区）：",
                WS_CHILD | WS_VISIBLE, S(18), S(14), S(404), S(22), hwnd, nullptr, cs->hInstance, nullptr);
            st->editHwnd = CreateWindowExW(
                WS_EX_CLIENTEDGE, L"EDIT", st->selectedName.c_str(),
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                S(18), S(40), S(318), S(30), hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdEditQuery)), cs->hInstance, nullptr);
            HWND hSearch = CreateWindowExW(
                0, L"BUTTON", L"搜索",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                S(344), S(40), S(78), S(30), hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdBtnSearch)), cs->hInstance, nullptr);

            st->statusHwnd = CreateWindowExW(
                0, L"STATIC", L"输入地名按回车搜索，双击下方结果即可应用",
                WS_CHILD | WS_VISIBLE, S(18), S(78), S(404), S(20), hwnd, nullptr, cs->hInstance, nullptr);

            st->listHwnd = CreateWindowExW(
                WS_EX_CLIENTEDGE, L"LISTBOX", nullptr,
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                S(18), S(102), S(404), S(176), hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdListResults)), cs->hInstance, nullptr);

            HWND hAuto = CreateWindowExW(
                0, L"BUTTON", L"恢复自动定位",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                S(18), S(290), S(112), S(32), hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdBtnAuto)), cs->hInstance, nullptr);
            HWND hOk = CreateWindowExW(
                0, L"BUTTON", L"使用所选地区",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                S(224), S(290), S(112), S(32), hwnd, reinterpret_cast<HMENU>(IDOK), cs->hInstance, nullptr);
            HWND hCancel = CreateWindowExW(
                0, L"BUTTON", L"取消",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                S(344), S(290), S(78), S(32), hwnd, reinterpret_cast<HMENU>(IDCANCEL), cs->hInstance, nullptr);

            auto setF = [&](HWND h, HFONT f) {
                if (h && f) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(f), TRUE);
            };
            setF(hTip, st->boldFont);
            setF(st->editHwnd, st->font);
            setF(hSearch, st->font);
            setF(st->statusHwnd, st->font);
            setF(st->listHwnd, st->font);
            setF(hAuto, st->font);
            setF(hOk, st->font);
            setF(hCancel, st->font);

            SetFocus(st->editHwnd);
            SendMessageW(st->editHwnd, EM_SETSEL, 0, -1);
        }
        return 0;
    }
    case kMsgSearchDone: {
        if (st && st->listHwnd) {
            SendMessageW(st->listHwnd, LB_RESETCONTENT, 0, 0);
            std::vector<GeoCandidate> copy;
            {
                std::lock_guard<std::mutex> lock(st->mtx);
                copy = st->candidates;
            }
            for (const auto& c : copy) {
                SendMessageW(st->listHwnd, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(c.fullLabel.c_str()));
            }
            if (!copy.empty()) {
                SendMessageW(st->listHwnd, LB_SETCURSEL, 0, 0);
                if (st->statusHwnd) {
                    std::wstring msgTxt = L"找到 " + std::to_wstring(copy.size()) + L" 个精确地区（双击或点击「使用所选地区」）";
                    SetWindowTextW(st->statusHwnd, msgTxt.c_str());
                }
            } else if (st->statusHwnd) {
                SetWindowTextW(st->statusHwnd, L"未找到匹配地区，请尝试加上市名（如：沈阳市皇姑区）");
            }
        }
        return 0;
    }
    case WM_COMMAND: {
        const WORD id = LOWORD(wParam);
        const WORD code = HIWORD(wParam);
        if (!st) break;

        if (id == kIdBtnSearch) {
            TriggerAsyncSearch(st);
            return 0;
        }
        if (id == kIdBtnAuto) {
            st->useAutoLocate = true;
            st->selectedName.clear();
            st->selectedLat = 0.0;
            st->selectedLon = 0.0;
            st->accepted = true;
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == IDOK || (id == kIdListResults && code == LBN_DBLCLK)) {
            int sel = st->listHwnd ? static_cast<int>(SendMessageW(st->listHwnd, LB_GETCURSEL, 0, 0)) : LB_ERR;
            bool picked = false;
            {
                std::lock_guard<std::mutex> lock(st->mtx);
                if (sel >= 0 && sel < static_cast<int>(st->candidates.size())) {
                    const auto& c = st->candidates[static_cast<size_t>(sel)];
                    st->selectedName = c.shortLabel;
                    st->selectedLat = c.lat;
                    st->selectedLon = c.lon;
                    st->useAutoLocate = false;
                    st->accepted = true;
                    st->done = true;
                    picked = true;
                }
            }
            if (picked) {
                DestroyWindow(hwnd);
            } else {
                TriggerAsyncSearch(st);
            }
            return 0;
        }
        if (id == IDCANCEL) {
            st->accepted = false;
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        if (st) {
            st->accepted = false;
            st->done = true;
        }
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        if (st) {
            st->alive.store(false, std::memory_order_release);
            if (st->font) { DeleteObject(st->font); st->font = nullptr; }
            if (st->boldFont) { DeleteObject(st->boldFont); st->boldFont = nullptr; }
        }
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool ShowDistrictSearchDialog(
    HINSTANCE hInst,
    HWND owner,
    std::wstring& inOutCity,
    double& inOutLat,
    double& inOutLon,
    bool& inOutHasCoords)
{
    static constexpr wchar_t kClass[] = L"LiquidGlassDistrictSearchDlgV3";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &DistrictSearchWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);

    const UINT dpi = owner ? GetDpiForWindow(owner) : GetDpiForSystem();
    const float dpiScale = static_cast<float>(dpi) / 96.0f;

    auto state = std::make_shared<DistrictSearchState>();
    state->selectedName = inOutCity;
    state->selectedLat = inOutLat;
    state->selectedLon = inOutLon;
    state->dpiScale = dpiScale;

    RECT rc{ 0, 0, static_cast<LONG>(std::lround(440.0f * dpiScale)), static_cast<LONG>(std::lround(338.0f * dpiScale)) };
    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    const DWORD exStyle = WS_EX_DLGMODALFRAME | WS_EX_TOPMOST;
    AdjustWindowRectExForDpi(&rc, style, FALSE, exStyle, dpi);

    const int dlgW = rc.right - rc.left;
    const int dlgH = rc.bottom - rc.top;
    HMONITOR hMon = owner
        ? MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST)
        : MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RECT workArea{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    if (GetMonitorInfoW(hMon, &mi)) {
        workArea = mi.rcWork;
    }
    const int dlgX = workArea.left + ((workArea.right - workArea.left) - dlgW) / 2;
    const int dlgY = workArea.top + ((workArea.bottom - workArea.top) - dlgH) / 2;

    HWND dlg = CreateWindowExW(
        exStyle, kClass, L"选择天气地区（支持精确到区 / 县）", style,
        dlgX, dlgY, dlgW, dlgH,
        owner, nullptr, hInst, &state);
    if (!dlg) {
        return false;
    }

    ShowWindow(dlg, SW_SHOW);
    SetForegroundWindow(dlg);
    if (state->editHwnd) {
        SetFocus(state->editHwnd);
    }

    MSG msg{};
    while (!state->done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN) {
            if (msg.wParam == VK_RETURN) {
                if (GetFocus() == state->listHwnd) {
                    SendMessageW(dlg, WM_COMMAND, IDOK, 0);
                } else {
                    SendMessageW(dlg, WM_COMMAND, kIdBtnSearch, 0);
                }
                continue;
            }
            if (msg.wParam == VK_ESCAPE) {
                SendMessageW(dlg, WM_COMMAND, IDCANCEL, 0);
                continue;
            }
        }
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    state->alive.store(false, std::memory_order_release);
    if (state->accepted) {
        if (state->useAutoLocate) {
            inOutCity.clear();
            inOutLat = 0.0;
            inOutLon = 0.0;
            inOutHasCoords = false;
        } else {
            inOutCity = state->selectedName;
            inOutLat = state->selectedLat;
            inOutLon = state->selectedLon;
            inOutHasCoords = true;
        }
        return true;
    }
    return false;
}

std::wstring WmoCodeToChinese(int code) {
    switch (code) {
    case 0: return L"晴";
    case 1: return L"大部晴朗";
    case 2: return L"多云";
    case 3: return L"阴";
    case 45:
    case 48: return L"雾";
    case 51:
    case 53:
    case 55: return L"毛毛雨";
    case 56:
    case 57: return L"冻雨";
    case 61: return L"小雨";
    case 63: return L"中雨";
    case 65: return L"大雨";
    case 66:
    case 67: return L"冻雨";
    case 71: return L"小雪";
    case 73: return L"中雪";
    case 75: return L"大雪";
    case 77: return L"雪粒";
    case 80:
    case 81:
    case 82: return L"阵雨";
    case 85:
    case 86: return L"阵雪";
    case 95: return L"雷阵雨";
    case 96:
    case 99: return L"雷雨冰雹";
    default: return L"多云";
    }
}

} // namespace

struct ClockWidget::WeatherBridge {
    std::atomic<bool> alive{ true };
    HWND notifyHwnd = nullptr;
    std::mutex mtx;
    std::wstring tempText;
    std::wstring descText;
    std::wstring metaText;
    WeatherKind kind = WeatherKind::Cloudy;
    bool hasIsDay = false;
    bool isNight = false;
    bool fetchSucceeded = false;
};

ClockWidget::ClockWidget()
    : WidgetBase(316.0f, 128.0f, 24.0f) {}

ClockWidget::~ClockWidget() {
    Destroy();
}

bool ClockWidget::OnCreateContent() {
    if (!Context()) {
        return false;
    }

    IDWriteFactory* dw = Context()->Graphics().DWriteFactory();
    if (!dw) {
        return false;
    }

    auto makeFmt = [&](const wchar_t* family, float size, DWRITE_FONT_WEIGHT w,
                       DWRITE_TEXT_ALIGNMENT align,
                       Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) -> bool {
        if (FAILED(dw->CreateTextFormat(family, nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                        DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", &out))) {
            return false;
        }
        out->SetTextAlignment(align);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        return true;
    };

    const wchar_t* fontMain = L"Segoe UI Variable Display";
    const wchar_t* fontText = L"Segoe UI Variable Text";
    if (!makeFmt(fontMain, 46.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, m_timeFormat) ||
        !makeFmt(fontMain, 15.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, m_secFormat) ||
        !makeFmt(fontText, 12.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, m_dateFormat) ||
        !makeFmt(fontText, 11.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_TRAILING, m_metaFormat) ||
        !makeFmt(fontMain, 24.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_TRAILING, m_weatherTempFormat) ||
        !makeFmt(fontText, 12.0f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_TRAILING, m_weatherDescFormat)) {
        return false;
    }

    if (SUCCEEDED(dw->CreateTypography(&m_tabularTypography)) && m_tabularTypography) {
        DWRITE_FONT_FEATURE tnum{ DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1 };
        m_tabularTypography->AddFontFeature(tnum);
    }

    m_showSeconds = Context()->ConfigMgr().Config().clockShowSeconds;
    m_use12Hour = Context()->ConfigMgr().Config().clockUse12Hour;
    LoadWeatherCache();

    m_weatherBridge = std::make_shared<WeatherBridge>();
    m_weatherBridge->notifyHwnd = OverlayHwnd();

    RefreshTimeText();
    if (!Context()->IsFullscreen()) {
        ScheduleNextAlignedTick();
        SetTimer(OverlayHwnd(), kTimerIdWeatherRefresh, 30 * 60 * 1000, nullptr);
    }
    FetchWeatherAsync();
    return true;
}

void ClockWidget::LoadWeatherCache() {
    const std::wstring path = AppPaths::GetWeatherCachePath();
    std::ifstream ifs(std::filesystem::path(path), std::ios::binary);
    if (!ifs.is_open()) return;
    try {
        nlohmann::json j = nlohmann::json::parse(ifs);
        if (j.is_object()) {
            const std::string t = j.value("temp", "");
            const std::string d = j.value("desc", "");
            const std::string m = j.value("meta", "");
            if (!t.empty()) m_tempText = ConfigManager::Utf8ToWide(t);
            if (!d.empty()) m_weatherDesc = ConfigManager::Utf8ToWide(d);
            if (!m.empty()) m_weatherMeta = ConfigManager::Utf8ToWide(m);
            m_weatherKind = static_cast<WeatherKind>(std::clamp(j.value("kind", 2), 0, 7));
        }
    } catch (...) {
    }
}

void ClockWidget::OnDestroyContent() {
    if (m_weatherBridge) {
        m_weatherBridge->alive.store(false, std::memory_order_release);
        m_weatherBridge.reset();
    }
    CancelTickTimer();
    if (OverlayHwnd()) {
        KillTimer(OverlayHwnd(), kTimerIdWeatherRefresh);
    }
    m_tabularTypography.Reset();
    m_weatherDescFormat.Reset();
    m_weatherTempFormat.Reset();
    m_metaFormat.Reset();
    m_dateFormat.Reset();
    m_secFormat.Reset();
    m_timeFormat.Reset();
}

void ClockWidget::OnAppendContextMenu(HMENU hMenu) {
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING | (m_showSeconds ? MF_CHECKED : MF_UNCHECKED), kMenuIdToggleSeconds, L"显示秒数");
    AppendMenuW(hMenu, MF_STRING | (m_use12Hour ? MF_CHECKED : MF_UNCHECKED), kMenuIdToggle12Hour, L"12 小时制");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, kMenuIdSetCity, L"设置天气地区（支持区 / 县）...");
    AppendMenuW(hMenu, MF_STRING, kMenuIdRefreshWeather, L"刷新天气");
}

bool ClockWidget::OnContextMenuCommand(UINT cmd) {
    if (cmd == kMenuIdRefreshWeather) {
        m_weatherDesc = L"刷新中...";
        RenderNow();
        FetchWeatherAsync();
        return true;
    }
    if (cmd == kMenuIdSetCity) {
        PromptWeatherCity();
        return true;
    }
    if (cmd == kMenuIdToggleSeconds) {
        m_showSeconds = !m_showSeconds;
        if (Context()) {
            Context()->ConfigMgr().Config().clockShowSeconds = m_showSeconds;
            Context()->ConfigMgr().Save();
        }
        CancelTickTimer();
        ScheduleNextAlignedTick();
        RenderNow();
        return true;
    }
    if (cmd == kMenuIdToggle12Hour) {
        m_use12Hour = !m_use12Hour;
        if (Context()) {
            Context()->ConfigMgr().Config().clockUse12Hour = m_use12Hour;
            Context()->ConfigMgr().Save();
        }
        RefreshTimeText();
        CancelTickTimer();
        ScheduleNextAlignedTick();
        RenderNow();
        return true;
    }
    return false;
}

bool ClockWidget::HitTestWeatherArea(float dipX, float dipY) const {
    return dipX >= WidthDip() - 128.0f && dipX <= WidthDip() - 10.0f &&
           dipY >= 12.0f && dipY <= 76.0f;
}

bool ClockWidget::OnPointerDown(float dipX, float dipY) {
    if (HitTestWeatherArea(dipX, dipY)) {
        m_pressedWeather = true;
        RenderNow();
        return true;
    }
    return false;
}

void ClockWidget::OnPointerMove(float dipX, float dipY) {
    bool hit = HitTestWeatherArea(dipX, dipY);
    if (hit != m_hoverWeather) {
        m_hoverWeather = hit;
        RenderNow();
    }
}

void ClockWidget::OnPointerLeave() {
    if (m_hoverWeather || m_pressedWeather) {
        m_hoverWeather = false;
        m_pressedWeather = false;
        RenderNow();
    }
}

void ClockWidget::OnPointerUp(float dipX, float dipY) {
    if (m_pressedWeather) {
        m_pressedWeather = false;
        if (HitTestWeatherArea(dipX, dipY)) {
            m_weatherDesc = L"刷新中...";
            RenderNow();
            FetchWeatherAsync();
        } else {
            RenderNow();
        }
    }
}

void ClockWidget::PromptWeatherCity() {
    if (!Context()) {
        return;
    }
    auto& cfg = Context()->ConfigMgr().Config();
    std::wstring city = cfg.weatherCity;
    double lat = cfg.weatherLat;
    double lon = cfg.weatherLon;
    bool hasCoords = cfg.weatherHasCoords;

    if (ShowDistrictSearchDialog(Context()->Instance(), OverlayHwnd(), city, lat, lon, hasCoords)) {
        cfg.weatherCity = city;
        cfg.weatherLat = lat;
        cfg.weatherLon = lon;
        cfg.weatherHasCoords = hasCoords;
        Context()->ConfigMgr().Save();
        m_weatherDesc = L"更新中...";
        RenderNow();
        FetchWeatherAsync();
    }
}

void ClockWidget::RefreshTimeText() {
    SYSTEMTIME st{};
    GetLocalTime(&st);

    m_isNight = (st.wHour >= 19 || st.wHour < 6);

    WORD hourDisp = st.wHour;
    if (m_use12Hour) {
        hourDisp = static_cast<WORD>(st.wHour % 12);
        if (hourDisp == 0) hourDisp = 12;
    }
    wchar_t hmBuf[16]{};
    swprintf_s(hmBuf, L"%02u:%02u", hourDisp, st.wMinute);
    m_hmText = hmBuf;

    wchar_t secBuf[16]{};
    if (m_use12Hour) {
        swprintf_s(secBuf, L"%s", st.wHour >= 12 ? L"PM" : L"AM");
    } else {
        swprintf_s(secBuf, L":%02u", st.wSecond);
    }
    m_secText = secBuf;

    static constexpr const wchar_t* kWeekdays[7] = {
        L"星期日", L"星期一", L"星期二", L"星期三", L"星期四", L"星期五", L"星期六"
    };
    const wchar_t* weekday = kWeekdays[st.wDayOfWeek % 7];

    wchar_t dateBuf[48]{};
    swprintf_s(dateBuf, L"%u月%u日  ·  %s", st.wMonth, st.wDay, weekday);
    m_dateText = dateBuf;
}

void ClockWidget::ScheduleNextAlignedTick() {
    if (!OverlayHwnd()) {
        return;
    }
    SYSTEMTIME st{};
    GetLocalTime(&st);
    UINT delayMs = 1000;
    if (m_showSeconds && !m_use12Hour) {
        delayMs = static_cast<UINT>(std::clamp(1000 - static_cast<int>(st.wMilliseconds) + 8, 40, 1050));
    } else {
        // 隐藏秒数或 12h 模式时按整分钟边界唤醒，将唤醒频率降低 60 倍
        const int remainMs = (60 - static_cast<int>(st.wSecond)) * 1000 - static_cast<int>(st.wMilliseconds) + 15;
        delayMs = static_cast<UINT>(std::clamp(remainMs, 1000, 61000));
    }
    SetTimer(OverlayHwnd(), kTimerIdSecondAlign, delayMs, nullptr);
}

void ClockWidget::CancelTickTimer() {
    if (OverlayHwnd()) {
        KillTimer(OverlayHwnd(), kTimerIdSecondAlign);
    }
}

void ClockWidget::FetchWeatherAsync() {
    auto bridge = m_weatherBridge;
    if (!bridge || !Context()) {
        return;
    }

    const auto& cfg = Context()->ConfigMgr().Config();
    const std::wstring cfgCity = TrimWide(cfg.weatherCity);
    const double cfgLat = cfg.weatherLat;
    const double cfgLon = cfg.weatherLon;
    const bool cfgHasCoords = cfg.weatherHasCoords;

    WorkerPool::Instance().Post([bridge, cfgCity, cfgLat, cfgLon, cfgHasCoords]() {
        double lat = cfgLat;
        double lon = cfgLon;
        bool hasCoords = cfgHasCoords;
        std::wstring cityLabel = cfgCity;

        // 1. 若用户只存了旧版城市名但无经纬度，先在线地理编码为精确区县坐标
        if (!hasCoords && !cfgCity.empty()) {
            auto cands = SearchDistrictsOnline(cfgCity);
            if (!cands.empty()) {
                lat = cands[0].lat;
                lon = cands[0].lon;
                cityLabel = cands[0].shortLabel;
                hasCoords = true;
            }
        }

        // 2. 自动定位模式：通过 ipwho.is 获取经纬度与中文城市/区
        if (!hasCoords) {
            std::string ipBody = HttpsGet(L"ipwho.is", L"/?lang=zh-CN", 4500);
            if (!ipBody.empty()) {
                try {
                    auto j = nlohmann::json::parse(ipBody);
                    if (j.value("success", false)) {
                        lat = j.value("latitude", 0.0);
                        lon = j.value("longitude", 0.0);
                        if (std::abs(lat) > 0.01 || std::abs(lon) > 0.01) {
                            hasCoords = true;
                            std::string c = j.value("city", "");
                            if (!c.empty()) {
                                cityLabel = ConfigManager::Utf8ToWide(c);
                            }
                        }
                    }
                } catch (...) {
                }
            }
        }

        if (!bridge->alive.load(std::memory_order_acquire)) {
            return;
        }

        std::wstring temp = L"--°";
        std::wstring desc = cityLabel.empty() ? L"本地天气" : cityLabel;
        std::wstring meta;
        WeatherKind kind = WeatherKind::Cloudy;
        bool hasIsDay = false;
        bool isNight = false;

        // 3. 使用 Open-Meteo 精准经纬度实时气象接口
        bool fetchOk = false;
        if (hasCoords) {
            wchar_t pathBuf[320]{};
            swprintf_s(
                pathBuf,
                L"/v1/forecast?latitude=%.5f&longitude=%.5f&current=temperature_2m,relative_humidity_2m,apparent_temperature,weather_code,is_day&daily=temperature_2m_max,temperature_2m_min&timezone=auto&forecast_days=1",
                lat, lon);
            std::string body = HttpsGet(L"api.open-meteo.com", pathBuf, 5000);
            if (!body.empty()) {
                try {
                    auto j = nlohmann::json::parse(body);
                    if (j.contains("current") && j["current"].is_object()) {
                        const auto& cur = j["current"];
                        if (cur.contains("temperature_2m") && cur["temperature_2m"].is_number()) {
                            int tRound = static_cast<int>(std::lround(cur["temperature_2m"].get<double>()));
                            temp = std::to_wstring(tRound) + L"°";
                            fetchOk = true;
                        }
                        int wmo = cur.value("weather_code", 2);
                        std::wstring cnDesc = WmoCodeToChinese(wmo);
                        if (!cityLabel.empty()) {
                            std::wstring shortName = cityLabel;
                            if (shortName.size() > 8) {
                                shortName = shortName.substr(0, 8);
                            }
                            desc = shortName + L" · " + cnDesc;
                        } else {
                            desc = cnDesc;
                        }

                        if (cur.contains("is_day") && cur["is_day"].is_number()) {
                            hasIsDay = true;
                            isNight = (cur["is_day"].get<int>() == 0);
                        }

                        if (wmo == 0 || wmo == 1) kind = WeatherKind::Clear;
                        else if (wmo == 2) kind = WeatherKind::PartlyCloudy;
                        else if (wmo == 3) kind = WeatherKind::Cloudy;
                        else if (wmo == 45 || wmo == 48) kind = WeatherKind::Fog;
                        else if (wmo >= 95) kind = WeatherKind::Thunder;
                        else if ((wmo >= 71 && wmo <= 77) || wmo == 85 || wmo == 86) kind = WeatherKind::Snow;
                        else if ((wmo >= 51 && wmo <= 67) || (wmo >= 80 && wmo <= 82)) kind = WeatherKind::Rain;
                        else kind = WeatherKind::Cloudy;

                        int hum = cur.value("relative_humidity_2m", -1);
                        bool hasFeel = cur.contains("apparent_temperature") && cur["apparent_temperature"].is_number();
                        int feelRound = hasFeel ? static_cast<int>(std::lround(cur["apparent_temperature"].get<double>())) : 0;
                        bool hasHiLo = false;
                        int hiRound = 0, loRound = 0;
                        if (j.contains("daily") && j["daily"].is_object()) {
                            const auto& daily = j["daily"];
                            if (daily.contains("temperature_2m_max") && daily["temperature_2m_max"].is_array() && !daily["temperature_2m_max"].empty() &&
                                daily.contains("temperature_2m_min") && daily["temperature_2m_min"].is_array() && !daily["temperature_2m_min"].empty()) {
                                hiRound = static_cast<int>(std::lround(daily["temperature_2m_max"][0].get<double>()));
                                loRound = static_cast<int>(std::lround(daily["temperature_2m_min"][0].get<double>()));
                                hasHiLo = true;
                            }
                        }

                        if (hasHiLo && hum >= 0) {
                            meta = std::to_wstring(hiRound) + L"°/" + std::to_wstring(loRound) + L"° · 湿" + std::to_wstring(hum) + L"%";
                        } else if (hasFeel && hum >= 0) {
                            meta = L"体感" + std::to_wstring(feelRound) + L"° · 湿" + std::to_wstring(hum) + L"%";
                        } else if (hasHiLo) {
                            meta = L"高" + std::to_wstring(hiRound) + L"° 低" + std::to_wstring(loRound) + L"°";
                        } else if (hum >= 0) {
                            meta = L"湿度 " + std::to_wstring(hum) + L"%";
                        }

                        if (fetchOk) {
                            try {
                                nlohmann::json cache;
                                cache["temp"] = ConfigManager::WideToUtf8(temp);
                                cache["desc"] = ConfigManager::WideToUtf8(desc);
                                cache["meta"] = ConfigManager::WideToUtf8(meta);
                                cache["kind"] = static_cast<int>(kind);
                                std::ofstream ofs(std::filesystem::path(AppPaths::GetWeatherCachePath()), std::ios::binary | std::ios::trunc);
                                if (ofs.is_open()) ofs << cache.dump();
                            } catch (...) {
                            }
                        }
                    }
                } catch (...) {
                }
            }
        }

        if (!bridge->alive.load(std::memory_order_acquire)) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(bridge->mtx);
            bridge->tempText = std::move(temp);
            bridge->descText = std::move(desc);
            bridge->metaText = std::move(meta);
            bridge->kind = kind;
            bridge->hasIsDay = hasIsDay;
            bridge->isNight = isNight;
            bridge->fetchSucceeded = fetchOk;
        }
        if (bridge->notifyHwnd && bridge->alive.load(std::memory_order_acquire)) {
            PostMessageW(bridge->notifyHwnd, kMsgWeatherUpdated, 0, 0);
        }
    });
}

bool ClockWidget::OnCustomMessage(UINT msg, WPARAM /*wParam*/, LPARAM /*lParam*/, LRESULT& outResult) {
    if (msg == kMsgWeatherUpdated && m_weatherBridge) {
        bool ok = false;
        {
            std::lock_guard<std::mutex> lock(m_weatherBridge->mtx);
            ok = m_weatherBridge->fetchSucceeded;
            if (ok || m_tempText == L"--°") {
                if (!m_weatherBridge->tempText.empty()) {
                    m_tempText = m_weatherBridge->tempText;
                }
                if (!m_weatherBridge->descText.empty()) {
                    m_weatherDesc = m_weatherBridge->descText;
                }
                if (!m_weatherBridge->metaText.empty()) {
                    m_weatherMeta = m_weatherBridge->metaText;
                }
                m_weatherKind = m_weatherBridge->kind;
                if (m_weatherBridge->hasIsDay) {
                    m_isNight = m_weatherBridge->isNight;
                }
            }
        }
        // 断网重试指数退避（60s -> 120s -> 300s），成功后恢复 30 分钟常规轮询
        if (OverlayHwnd()) {
            if (ok) {
                m_weatherFailStreak = 0;
                SetTimer(OverlayHwnd(), kTimerIdWeatherRefresh, 30 * 60 * 1000, nullptr);
            } else {
                m_weatherFailStreak = std::min(m_weatherFailStreak + 1, 4);
                const UINT backoffMs = (m_weatherFailStreak == 1) ? 60000u : ((m_weatherFailStreak == 2) ? 120000u : 300000u);
                SetTimer(OverlayHwnd(), kTimerIdWeatherRefresh, backoffMs, nullptr);
            }
        }
        RenderNow();
        outResult = 0;
        return true;
    }
    return false;
}

void ClockWidget::OnWidgetTimer(UINT_PTR timerId) {
    if (timerId == kTimerIdSecondAlign) {
        CancelTickTimer();
        RefreshTimeText();
        RenderNow();
        ScheduleNextAlignedTick();
    } else if (timerId == kTimerIdWeatherRefresh) {
        FetchWeatherAsync();
    }
}

void ClockWidget::OnFullscreenStateChanged(bool isFullscreen) {
    if (isFullscreen) {
        CancelTickTimer();
    } else {
        RefreshTimeText();
        ScheduleNextAlignedTick();
        if (OverlayHwnd()) {
            SetTimer(OverlayHwnd(), kTimerIdWeatherRefresh, 30 * 60 * 1000, nullptr);
        }
    }
}

void ClockWidget::DrawWeatherIcon(ID2D1DeviceContext* dc, float cx, float cy, WeatherKind kind, bool isNight, bool useDarkInk) const {
    using Microsoft::WRL::ComPtr;
    if (!dc || !Context()) {
        return;
    }
    ID2D1Factory1* factory = Context()->Graphics().D2DFactory();
    if (!factory) {
        return;
    }

    ComPtr<ID2D1SolidColorBrush> sunBrush;
    ComPtr<ID2D1SolidColorBrush> sunGlowBrush;
    ComPtr<ID2D1SolidColorBrush> moonBrush;
    ComPtr<ID2D1SolidColorBrush> cloudBackBrush;
    ComPtr<ID2D1SolidColorBrush> cloudFrontBrush;
    ComPtr<ID2D1SolidColorBrush> rainBrush;
    ComPtr<ID2D1SolidColorBrush> snowBrush;
    ComPtr<ID2D1SolidColorBrush> fogBrush;

    dc->CreateSolidColorBrush(useDarkInk ? D2D1::ColorF(0.95f, 0.64f, 0.08f, 0.98f) : D2D1::ColorF(1.0f, 0.82f, 0.30f, 0.98f), &sunBrush);
    dc->CreateSolidColorBrush(useDarkInk ? D2D1::ColorF(0.98f, 0.72f, 0.16f, 0.24f) : D2D1::ColorF(1.0f, 0.80f, 0.28f, 0.22f), &sunGlowBrush);
    dc->CreateSolidColorBrush(useDarkInk ? D2D1::ColorF(0.24f, 0.36f, 0.56f, 0.90f) : D2D1::ColorF(0.90f, 0.94f, 1.0f, 0.94f), &moonBrush);
    dc->CreateSolidColorBrush(useDarkInk ? D2D1::ColorF(0.36f, 0.48f, 0.64f, 0.65f) : D2D1::ColorF(0.78f, 0.86f, 0.96f, 0.65f), &cloudBackBrush);
    dc->CreateSolidColorBrush(useDarkInk ? D2D1::ColorF(0.20f, 0.30f, 0.46f, 0.82f) : D2D1::ColorF(0.97f, 0.98f, 1.0f, 0.94f), &cloudFrontBrush);
    dc->CreateSolidColorBrush(useDarkInk ? D2D1::ColorF(0.14f, 0.48f, 0.86f, 0.95f) : D2D1::ColorF(0.54f, 0.82f, 1.0f, 0.95f), &rainBrush);
    dc->CreateSolidColorBrush(useDarkInk ? D2D1::ColorF(0.24f, 0.44f, 0.68f, 0.92f) : D2D1::ColorF(0.92f, 0.97f, 1.0f, 0.95f), &snowBrush);
    dc->CreateSolidColorBrush(useDarkInk ? D2D1::ColorF(0.22f, 0.34f, 0.50f, 0.78f) : D2D1::ColorF(0.88f, 0.93f, 1.0f, 0.82f), &fogBrush);

    ComPtr<ID2D1StrokeStyle> roundStroke;
    D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
        D2D1_LINE_JOIN_ROUND);
    factory->CreateStrokeStyle(sp, nullptr, 0, &roundStroke);

    auto drawCloud = [&](float x, float y, float s, ID2D1Brush* br) {
        if (!br) return;
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x - 4.2f * s, y + 1.0f * s), 4.0f * s, 3.8f * s), br);
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 0.4f * s, y - 2.0f * s), 5.0f * s, 4.8f * s), br);
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + 5.2f * s, y + 1.2f * s), 3.6f * s, 3.4f * s), br);
        dc->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(x - 7.8f * s, y + 0.6f * s, x + 8.4f * s, y + 4.8f * s), 2.2f * s, 2.2f * s),
            br);
    };

    switch (kind) {
    case WeatherKind::Clear:
        if (isNight && moonBrush) {
            ComPtr<ID2D1EllipseGeometry> outerMoon;
            ComPtr<ID2D1EllipseGeometry> cutMoon;
            ComPtr<ID2D1PathGeometry> crescent;
            if (SUCCEEDED(factory->CreateEllipseGeometry(D2D1::Ellipse(D2D1::Point2F(cx, cy), 7.2f, 7.2f), &outerMoon)) &&
                SUCCEEDED(factory->CreateEllipseGeometry(D2D1::Ellipse(D2D1::Point2F(cx + 3.4f, cy - 2.4f), 6.2f, 6.2f), &cutMoon)) &&
                SUCCEEDED(factory->CreatePathGeometry(&crescent))) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(crescent->Open(&sink))) {
                    outerMoon->CombineWithGeometry(cutMoon.Get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr, sink.Get());
                    sink->Close();
                    dc->FillGeometry(crescent.Get(), moonBrush.Get());
                }
            }
        } else if (sunBrush) {
            if (sunGlowBrush) {
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 9.0f, 9.0f), sunGlowBrush.Get());
            }
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 5.2f, 5.2f), sunBrush.Get());
            constexpr float kPi = 3.14159265f;
            for (int i = 0; i < 8; ++i) {
                float a = static_cast<float>(i) * (kPi * 0.25f);
                float c = std::cos(a);
                float s = std::sin(a);
                dc->DrawLine(
                    D2D1::Point2F(cx + c * 7.2f, cy + s * 7.2f),
                    D2D1::Point2F(cx + c * 9.4f, cy + s * 9.4f),
                    sunBrush.Get(), 1.4f, roundStroke.Get());
            }
        }
        break;

    case WeatherKind::PartlyCloudy:
        if (!isNight && sunBrush) {
            if (sunGlowBrush) {
                dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 4.2f, cy - 4.0f), 6.8f, 6.8f), sunGlowBrush.Get());
            }
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 4.2f, cy - 4.0f), 4.6f, 4.6f), sunBrush.Get());
        } else if (moonBrush) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 4.2f, cy - 4.2f), 4.2f, 4.2f), moonBrush.Get());
        }
        drawCloud(cx - 1.2f, cy + 2.2f, 0.92f, cloudFrontBrush.Get());
        break;

    case WeatherKind::Cloudy:
    case WeatherKind::Unknown:
        drawCloud(cx + 2.8f, cy - 2.4f, 0.72f, cloudBackBrush.Get());
        drawCloud(cx - 1.0f, cy + 1.8f, 0.95f, cloudFrontBrush.Get());
        break;

    case WeatherKind::Rain:
        drawCloud(cx, cy - 1.8f, 0.88f, cloudFrontBrush.Get());
        if (rainBrush) {
            dc->DrawLine(D2D1::Point2F(cx - 4.0f, cy + 4.5f), D2D1::Point2F(cx - 5.2f, cy + 8.5f), rainBrush.Get(), 1.5f, roundStroke.Get());
            dc->DrawLine(D2D1::Point2F(cx + 0.5f, cy + 4.8f), D2D1::Point2F(cx - 0.7f, cy + 8.8f), rainBrush.Get(), 1.5f, roundStroke.Get());
            dc->DrawLine(D2D1::Point2F(cx + 4.8f, cy + 4.5f), D2D1::Point2F(cx + 3.6f, cy + 8.5f), rainBrush.Get(), 1.5f, roundStroke.Get());
        }
        break;

    case WeatherKind::Snow:
        drawCloud(cx, cy - 1.8f, 0.88f, cloudFrontBrush.Get());
        if (snowBrush) {
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - 4.5f, cy + 6.4f), 1.4f, 1.4f), snowBrush.Get());
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 0.2f, cy + 7.4f), 1.4f, 1.4f), snowBrush.Get());
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 4.8f, cy + 6.4f), 1.4f, 1.4f), snowBrush.Get());
        }
        break;

    case WeatherKind::Fog:
        if (fogBrush) {
            dc->DrawLine(D2D1::Point2F(cx - 8.0f, cy - 4.5f), D2D1::Point2F(cx + 6.0f, cy - 4.5f), fogBrush.Get(), 1.8f, roundStroke.Get());
            dc->DrawLine(D2D1::Point2F(cx - 5.5f, cy), D2D1::Point2F(cx + 8.5f, cy), fogBrush.Get(), 1.8f, roundStroke.Get());
            dc->DrawLine(D2D1::Point2F(cx - 7.5f, cy + 4.5f), D2D1::Point2F(cx + 5.0f, cy + 4.5f), fogBrush.Get(), 1.8f, roundStroke.Get());
        }
        break;

    case WeatherKind::Thunder:
        drawCloud(cx, cy - 2.2f, 0.86f, cloudFrontBrush.Get());
        if (sunBrush) {
            ComPtr<ID2D1PathGeometry> bolt;
            if (SUCCEEDED(factory->CreatePathGeometry(&bolt))) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(bolt->Open(&sink))) {
                    sink->BeginFigure(D2D1::Point2F(cx + 0.8f, cy + 2.5f), D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddLine(D2D1::Point2F(cx - 2.4f, cy + 6.4f));
                    sink->AddLine(D2D1::Point2F(cx + 0.2f, cy + 6.4f));
                    sink->AddLine(D2D1::Point2F(cx - 1.6f, cy + 10.2f));
                    sink->AddLine(D2D1::Point2F(cx + 3.0f, cy + 5.2f));
                    sink->AddLine(D2D1::Point2F(cx + 0.6f, cy + 5.2f));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    sink->Close();
                    dc->FillGeometry(bolt.Get(), sunBrush.Get());
                }
            }
        }
        break;
    }
}

void ClockWidget::OnDrawContent(ID2D1DeviceContext* dc, float widthDip, float heightDip, bool useDarkInk) {
    using Microsoft::WRL::ComPtr;
    if (!Context() || !dc) {
        return;
    }
    IDWriteFactory* dw = Context()->Graphics().DWriteFactory();
    if (!dw) {
        return;
    }

    ComPtr<ID2D1SolidColorBrush> underBrush;
    ComPtr<ID2D1SolidColorBrush> primaryBrush;
    ComPtr<ID2D1SolidColorBrush> secondaryBrush;
    ComPtr<ID2D1SolidColorBrush> mutedBrush;
    if (useDarkInk) {
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.50f), &underBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.11f, 0.19f, 0.92f), &primaryBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.10f, 0.16f, 0.26f, 0.78f), &secondaryBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.14f, 0.22f, 0.34f, 0.62f), &mutedBrush);
    } else {
        dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.28f), &underBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f), &primaryBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.94f, 0.97f, 1.0f, 0.84f), &secondaryBrush);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.88f, 0.93f, 1.0f, 0.66f), &mutedBrush);
    }

    float hmEndX = 148.0f;
    if (m_timeFormat && primaryBrush) {
        ComPtr<IDWriteTextLayout> hmLayout;
        if (SUCCEEDED(dw->CreateTextLayout(
                m_hmText.c_str(), static_cast<UINT32>(m_hmText.size()),
                m_timeFormat.Get(), 170.0f, 60.0f, &hmLayout))) {
            if (m_tabularTypography) {
                DWRITE_TEXT_RANGE range{ 0, static_cast<UINT32>(m_hmText.size()) };
                hmLayout->SetTypography(m_tabularTypography.Get(), range);
            }
            DWRITE_TEXT_METRICS metrics{};
            if (SUCCEEDED(hmLayout->GetMetrics(&metrics))) {
                hmEndX = 20.0f + metrics.widthIncludingTrailingWhitespace;
            }
            if (underBrush) {
                dc->DrawTextLayout(D2D1::Point2F(20.0f, 14.0f + 1.0f), hmLayout.Get(), underBrush.Get());
            }
            dc->DrawTextLayout(D2D1::Point2F(20.0f, 14.0f), hmLayout.Get(), primaryBrush.Get());
        }
    }

    if ((m_showSeconds || m_use12Hour) && m_secFormat && mutedBrush) {
        ComPtr<IDWriteTextLayout> secLayout;
        if (SUCCEEDED(dw->CreateTextLayout(
                m_secText.c_str(), static_cast<UINT32>(m_secText.size()),
                m_secFormat.Get(), 40.0f, 24.0f, &secLayout))) {
            if (m_tabularTypography) {
                DWRITE_TEXT_RANGE range{ 0, static_cast<UINT32>(m_secText.size()) };
                secLayout->SetTypography(m_tabularTypography.Get(), range);
            }
            dc->DrawTextLayout(D2D1::Point2F(hmEndX + 4.0f, 41.0f), secLayout.Get(), mutedBrush.Get());
        }
    }

    if (m_hoverWeather || m_pressedWeather) {
        ComPtr<ID2D1SolidColorBrush> wHovBr;
        float a = m_pressedWeather ? 0.24f : 0.14f;
        dc->CreateSolidColorBrush(
            useDarkInk ? D2D1::ColorF(1.0f, 1.0f, 1.0f, a * 1.6f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, a),
            &wHovBr);
        if (wHovBr) {
            dc->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(widthDip - 128.0f, 14.0f, widthDip - 12.0f, 74.0f), 12.0f, 12.0f),
                wHovBr.Get());
        }
    }

    float tempWidth = 44.0f;
    if (m_weatherTempFormat && primaryBrush) {
        ComPtr<IDWriteTextLayout> tempLayout;
        if (SUCCEEDED(dw->CreateTextLayout(
                m_tempText.c_str(), static_cast<UINT32>(m_tempText.size()),
                m_weatherTempFormat.Get(), 86.0f, 34.0f, &tempLayout))) {
            if (m_tabularTypography) {
                DWRITE_TEXT_RANGE range{ 0, static_cast<UINT32>(m_tempText.size()) };
                tempLayout->SetTypography(m_tabularTypography.Get(), range);
            }
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(tempLayout->GetMetrics(&tm))) {
                tempWidth = tm.widthIncludingTrailingWhitespace;
            }
            const float boxLeft = widthDip - 20.0f - 86.0f;
            if (underBrush) {
                dc->DrawTextLayout(D2D1::Point2F(boxLeft, 19.0f + 1.0f), tempLayout.Get(), underBrush.Get());
            }
            dc->DrawTextLayout(D2D1::Point2F(boxLeft, 19.0f), tempLayout.Get(), primaryBrush.Get());
        }
    }

    const float iconCx = std::max(hmEndX + 44.0f, widthDip - 20.0f - tempWidth - 16.0f);
    DrawWeatherIcon(dc, iconCx, 35.0f, m_weatherKind, m_isNight, useDarkInk);

    if (m_weatherDescFormat && secondaryBrush) {
        D2D1_RECT_F descRect = D2D1::RectF(widthDip - 148.0f, 52.0f, widthDip - 20.0f, 70.0f);
        dc->DrawTextW(m_weatherDesc.c_str(), static_cast<UINT32>(m_weatherDesc.size()),
                      m_weatherDescFormat.Get(), descRect, secondaryBrush.Get());
    }

    {
        const D2D1_COLOR_F midColor = useDarkInk
            ? D2D1::ColorF(0.10f, 0.18f, 0.30f, 0.14f)
            : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f);
        const D2D1_COLOR_F edgeColor = useDarkInk
            ? D2D1::ColorF(0.10f, 0.18f, 0.30f, 0.02f)
            : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.03f);
        D2D1_GRADIENT_STOP divStops[3]{
            { 0.0f, edgeColor },
            { 0.5f, midColor },
            { 1.0f, edgeColor }
        };
        ComPtr<ID2D1GradientStopCollection> divCol;
        if (SUCCEEDED(dc->CreateGradientStopCollection(divStops, 3, &divCol))) {
            ComPtr<ID2D1LinearGradientBrush> divBr;
            if (SUCCEEDED(dc->CreateLinearGradientBrush(
                    D2D1::LinearGradientBrushProperties(D2D1::Point2F(20.0f, 84.0f), D2D1::Point2F(widthDip - 20.0f, 84.0f)),
                    divCol.Get(), &divBr))) {
                dc->DrawLine(D2D1::Point2F(20.0f, 84.0f), D2D1::Point2F(widthDip - 20.0f, 84.0f), divBr.Get(), 0.75f);
            }
        }
    }

    if (m_dateFormat && secondaryBrush) {
        D2D1_RECT_F dateRect = D2D1::RectF(20.0f, 92.0f, widthDip - 156.0f, heightDip - 12.0f);
        dc->DrawTextW(m_dateText.c_str(), static_cast<UINT32>(m_dateText.size()),
                      m_dateFormat.Get(), dateRect, secondaryBrush.Get());
    }
    if (!m_weatherMeta.empty() && m_metaFormat && mutedBrush) {
        D2D1_RECT_F metaRect = D2D1::RectF(widthDip - 152.0f, 92.0f, widthDip - 20.0f, heightDip - 12.0f);
        dc->DrawTextW(m_weatherMeta.c_str(), static_cast<UINT32>(m_weatherMeta.size()),
                      m_metaFormat.Get(), metaRect, mutedBrush.Get());
    }
}

} // namespace lg
