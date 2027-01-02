#include "core/MediaService.h"
#include "core/AppPaths.h"
#include "core/ConfigManager.h"
#include "core/GraphicsDevice.h"
#include "core/WorkerPool.h"

#include <wincodec.h>
#include <winhttp.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Storage.Streams.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

namespace lg {

namespace wmc = winrt::Windows::Media::Control;
namespace wss = winrt::Windows::Storage::Streams;

namespace {

std::wstring ToLowerWide(std::wstring s) {
    for (wchar_t& c : s) {
        if (c >= L'A' && c <= L'Z') {
            c = static_cast<wchar_t>(c - L'A' + L'a');
        }
    }
    return s;
}

std::wstring GetExeStemFromHwnd(HWND hwnd) {
    if (!hwnd) return {};
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) return {};
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return {};
    wchar_t buf[MAX_PATH]{};
    DWORD sz = MAX_PATH;
    std::wstring out;
    if (QueryFullProcessImageNameW(hProc, 0, buf, &sz)) {
        out = ToLowerWide(std::filesystem::path(buf).stem().wstring());
    }
    CloseHandle(hProc);
    return out;
}

bool AppIdMatchesExeStem(const std::wstring& appId, const std::wstring& exeStem) {
    if (appId.empty() || exeStem.empty()) {
        return false;
    }
    const std::wstring appLow = ToLowerWide(appId);
    std::wstring appStem = appLow;
    if (appStem.size() > 4 && appStem.compare(appStem.size() - 4, 4, L".exe") == 0) {
        appStem.resize(appStem.size() - 4);
    }
    if (appStem == exeStem) {
        return true;
    }
    // 防止 3 字符短进程名（如 arc / cmd）子串误命中无关 AUMID
    if (exeStem.size() >= 4 && appStem.find(exeStem) != std::wstring::npos) {
        return true;
    }
    if (appStem.size() >= 4 && exeStem.find(appStem) != std::wstring::npos) {
        return true;
    }
    return false;
}

MediaService* g_activeMediaService = nullptr;

std::wstring FriendlyAppName(const std::wstring& appId) {
    const std::wstring low = ToLowerWide(appId);
    if (low.find(L"cloudmusic") != std::wstring::npos) return L"网易云音乐";
    if (low.find(L"qqmusic") != std::wstring::npos) return L"QQ音乐";
    if (low.find(L"kugou") != std::wstring::npos) return L"酷狗音乐";
    if (low.find(L"kuwo") != std::wstring::npos) return L"酷我音乐";
    if (low.find(L"spotify") != std::wstring::npos) return L"Spotify";
    if (low.find(L"applemusic") != std::wstring::npos) return L"Apple Music";
    if (low.find(L"msedge") != std::wstring::npos) return L"Edge";
    if (low.find(L"chrome") != std::wstring::npos) return L"Chrome";
    if (low.find(L"firefox") != std::wstring::npos) return L"Firefox";
    return appId;
}

std::wstring StripTitleBrackets(const std::wstring& s) {
    // 去掉中文/英文括号里的版本后缀，如 "南方姑娘（弹唱版）" -> "南方姑娘"
    std::wstring out;
    out.reserve(s.size());
    int depth = 0;
    for (wchar_t ch : s) {
        if (ch == L'(' || ch == L'（' || ch == L'[' || ch == L'【') {
            ++depth;
        } else if (ch == L')' || ch == L'）' || ch == L']' || ch == L'】') {
            if (depth > 0) --depth;
        } else if (depth == 0) {
            out.push_back(ch);
        }
    }
    while (!out.empty() && (out.back() == L' ' || out.back() == L'\t' || out.back() == L'-')) {
        out.pop_back();
    }
    return out.empty() ? s : out;
}

std::string UrlEncodeUtf8(const std::string& s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::string HttpGetHttps(const wchar_t* host, const std::wstring& pathAndQuery, const wchar_t* extraHeaders = nullptr) {
    auto tryWith = [&](DWORD accessType) -> std::string {
        std::string body;
        HINTERNET hSession = WinHttpOpen(L"Vellum/1.2", accessType, nullptr, nullptr, 0);
        if (!hSession) {
            return body;
        }
        WinHttpSetTimeouts(hSession, 6000, 6000, 6000, 6000);
        HINTERNET hConnect = WinHttpConnect(hSession, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
        if (hConnect) {
            HINTERNET hRequest = WinHttpOpenRequest(
                hConnect, L"GET", pathAndQuery.c_str(), nullptr,
                WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
            if (hRequest) {
                LPCWSTR hdrs = extraHeaders ? extraHeaders : WINHTTP_NO_ADDITIONAL_HEADERS;
                DWORD hdrLen = extraHeaders ? static_cast<DWORD>(-1) : 0;
                if (WinHttpSendRequest(hRequest, hdrs, hdrLen, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                    WinHttpReceiveResponse(hRequest, nullptr)) {
                    DWORD statusCode = 0;
                    DWORD statusSize = sizeof(statusCode);
                    WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                        WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);
                    if (statusCode == 200) {
                        DWORD avail = 0;
                        while (WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0 && body.size() < 262144) {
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
    std::string res = tryWith(WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY);
    if (res.empty()) {
        res = tryWith(WINHTTP_ACCESS_TYPE_DEFAULT_PROXY);
    }
    return res;
}

std::wstring MakeLyricsCacheFilePath(const std::wstring& trackKey) {
    const std::filesystem::path dir = AppPaths::GetLyricsCacheDir();

    size_t h = std::hash<std::wstring>{}(trackKey);
    wchar_t name[32]{};
    swprintf_s(name, L"v3_%016llx.lrc", static_cast<unsigned long long>(h));
    return (dir / name).wstring();
}

void TrimLyricsCacheIfNeeded(size_t maxFiles = 200) {
    std::error_code ec;
    const auto dir = AppPaths::GetLyricsCacheDir();
    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> files;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        if (!e.is_regular_file(ec)) continue;
        files.emplace_back(e.last_write_time(ec), e.path());
    }
    if (files.size() <= maxFiles) {
        return;
    }
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
        return a.first < b.first;
    });
    const size_t toRemove = files.size() - maxFiles;
    for (size_t i = 0; i < toRemove; ++i) {
        std::filesystem::remove(files[i].second, ec);
    }
}

} // namespace

struct MediaService::Bridge {
    std::atomic<bool> alive{ true };
    std::atomic<bool> cdpEnabled{ false };
    std::atomic<bool> cdpThreadRunning{ false };
    std::atomic<uint64_t> activeLyricGen{ 0 };
    HWND notifyHwnd = nullptr;

    std::mutex mtx;
    wmc::GlobalSystemMediaTransportControlsSessionManager pendingSessionManager{ nullptr };
    bool hasPendingSessionManager = false;
    bool mediaQueryNeeded = false;
    std::wstring title;
    std::wstring artist;
    bool isPlaying = false;
    bool playbackDirty = false;
    bool hasSession = false;
    bool coverDirty = false;
    std::vector<uint8_t> coverBgra;
    UINT coverW = 0;
    UINT coverH = 0;
    D2D1_COLOR_F coverAccent = D2D1::ColorF(0.45f, 0.72f, 1.0f, 1.0f);
    bool coverHasAccent = false;
    bool sessionReattachNeeded = false;
    bool timelineDirty = false;
    bool cdpProgressDirty = false;
    double cdpPosSec = 0.0;
    double cdpDurSec = 0.0;
    bool cdpIsPlaying = false;
    bool cdpHasPlaying = false;

    bool lyricsDirty = false;
    std::wstring lyricsTrackKey;
    std::vector<LyricLine> lyrics;
    double lyricsDurationSec = 0.0;
};

MediaService::~MediaService() {
    Shutdown();
}

bool MediaService::Initialize(GraphicsDevice& graphics, HWND hostHwnd, bool onlineLyricsEnabled, bool enableNcmCdpSync) {
    Shutdown();

    QueryPerformanceFrequency(&m_qpcFreq);
    m_graphics = &graphics;
    m_hostHwnd = hostHwnd;
    m_onlineLyricsEnabled = onlineLyricsEnabled;
    m_enableNcmCdpSync = enableNcmCdpSync;

    if (!m_graphics->CreateD2DDeviceContext(m_decodeContext)) {
        return false;
    }

    m_bridge = std::make_shared<Bridge>();
    m_bridge->notifyHwnd = m_hostHwnd;
    m_bridge->cdpEnabled.store(enableNcmCdpSync, std::memory_order_release);
    g_activeMediaService = this;
    m_fgHook = SetWinEventHook(
        EVENT_SYSTEM_FOREGROUND,
        EVENT_SYSTEM_FOREGROUND,
        nullptr,
        &MediaService::ForegroundWinEventProc,
        0,
        0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    InitSmtcAsync();
    if (m_enableNcmCdpSync) {
        StartNcmCdpSyncThread();
    }
    return true;
}

void MediaService::SetNcmCdpSyncEnabled(bool enabled) {
    m_enableNcmCdpSync = enabled;
    if (!m_bridge) {
        return;
    }
    m_bridge->cdpEnabled.store(enabled, std::memory_order_release);
    if (enabled) {
        StartNcmCdpSyncThread();
    } else {
        StopNcmCdpSyncThread();
    }
}

void MediaService::StopNcmCdpSyncThread() {
    if (m_bridge) {
        m_bridge->cdpEnabled.store(false, std::memory_order_release);
    }
    if (m_cdpThread.joinable()) {
        m_cdpThread.join();
    }
}

void MediaService::StartNcmCdpSyncThread() {
    auto bridge = m_bridge;
    if (!bridge || !bridge->cdpEnabled.load(std::memory_order_acquire)) {
        return;
    }
    if (m_cdpThread.joinable()) {
        if (bridge->cdpThreadRunning.load(std::memory_order_acquire)) {
            return;
        }
        m_cdpThread.join();
    }
    if (bridge->cdpThreadRunning.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    // 受控可 join 后台线程：严格检查网易云页面域名，关闭设置后立即退出，绝不误连无关 9222 调试端口
    m_cdpThread = std::thread([bridge]() {
        struct RunGuard {
            std::atomic<bool>& flag;
            ~RunGuard() { flag.store(false, std::memory_order_release); }
        } guard{ bridge->cdpThreadRunning };

        while (bridge->alive.load(std::memory_order_acquire) &&
               bridge->cdpEnabled.load(std::memory_order_acquire)) {
            std::string targetsJson;
            HINTERNET hSess = WinHttpOpen(L"VellumCDP/1.2", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0);
            if (hSess) {
                WinHttpSetTimeouts(hSess, 600, 600, 600, 600);
                HINTERNET hConn = WinHttpConnect(hSess, L"127.0.0.1", 9222, 0);
                if (hConn) {
                    HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", L"/json", nullptr,
                                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
                    if (hReq) {
                        if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                            WinHttpReceiveResponse(hReq, nullptr)) {
                            DWORD avail = 0;
                            while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0 && targetsJson.size() < 65536) {
                                size_t oldSz = targetsJson.size();
                                targetsJson.resize(oldSz + avail);
                                DWORD rd = 0;
                                if (!WinHttpReadData(hReq, targetsJson.data() + oldSz, avail, &rd) || rd == 0) {
                                    targetsJson.resize(oldSz);
                                    break;
                                }
                                targetsJson.resize(oldSz + rd);
                            }
                        }
                        WinHttpCloseHandle(hReq);
                    }
                    WinHttpCloseHandle(hConn);
                }
                WinHttpCloseHandle(hSess);
            }

            std::string wsPath;
            if (!targetsJson.empty()) {
                try {
                    auto arr = nlohmann::json::parse(targetsJson);
                    if (arr.is_array()) {
                        for (const auto& item : arr) {
                            if (item.value("type", "") != "page") continue;
                            std::string url = item.value("url", "");
                            std::transform(url.begin(), url.end(), url.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                            // 严格匹配网易云客户端页面，拒绝误连 Chrome / VS Code / 其他 Electron 调试端
                            if (url.find("orpheus") == std::string::npos &&
                                url.find("cloudmusic") == std::string::npos &&
                                url.find("music.163.com") == std::string::npos) {
                                continue;
                            }
                            std::string wsUrl = item.value("webSocketDebuggerUrl", "");
                            auto pos = wsUrl.find("/devtools/");
                            if (pos != std::string::npos) {
                                wsPath = wsUrl.substr(pos);
                                break;
                            }
                        }
                    }
                } catch (...) {
                }
            }

            if (wsPath.empty()) {
                for (int k = 0; k < 40 &&
                     bridge->alive.load(std::memory_order_acquire) &&
                     bridge->cdpEnabled.load(std::memory_order_acquire); ++k) {
                    Sleep(100);
                }
                continue;
            }

            HINTERNET hWsSess = WinHttpOpen(L"VellumCDP/1.2", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0);
            if (!hWsSess) {
                Sleep(1000);
                continue;
            }
            WinHttpSetTimeouts(hWsSess, 1500, 1500, 1500, 1500);
            HINTERNET hWsConn = WinHttpConnect(hWsSess, L"127.0.0.1", 9222, 0);
            HINTERNET hWsReq = hWsConn
                ? WinHttpOpenRequest(hWsConn, L"GET", ConfigManager::Utf8ToWide(wsPath).c_str(), nullptr,
                                     WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0)
                : nullptr;
            HINTERNET hWs = nullptr;
            if (hWsReq) {
                WinHttpSetOption(hWsReq, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0);
                if (WinHttpSendRequest(hWsReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                    WinHttpReceiveResponse(hWsReq, nullptr)) {
                    hWs = WinHttpWebSocketCompleteUpgrade(hWsReq, 0);
                }
                WinHttpCloseHandle(hWsReq);
            }

            if (hWs) {
                // 纯只读 DOM / 进度滑块零侵入同步：
                // 严禁调用 legacyNativeCmder.appendRegisterCall('PlayProgress'/'Load', ...)，
                // 网易云 3.1+ 的 registerCallMap 为空时会直接覆写 window.channel.registerCall，
                // 导致网易云自身进度条回调被顶掉而彻底卡在 00:00 不动！
                static constexpr char kEvalExpr[] =
                    "(() => {"
                    "  var parseT = function(s) {"
                    "    var p = s.split(':').map(Number);"
                    "    if (p.length === 2 && isFinite(p[0]) && isFinite(p[1])) return p[0] * 60 + p[1];"
                    "    if (p.length === 3 && isFinite(p[0]) && isFinite(p[1]) && isFinite(p[2])) return p[0] * 3600 + p[1] * 60 + p[2];"
                    "    return -1;"
                    "  };"
                    "  var st = window.__lgNcmDomSync || (window.__lgNcmDomSync = { lastCur: -1, lastTs: 0, moving: false });"
                    "  var cur = -1, dur = 0;"
                    "  var bestDiff = -1, bestMax = -1;"
                    "  var nodes = document.querySelectorAll('.curtime-thumb, [class*=\"TimeWarpper\"], [class*=\"curtime\"], [class*=\"time\"]');"
                    "  for (var i = 0; i < nodes.length; ++i) {"
                    "    var txt = (nodes[i].textContent || '').trim();"
                    "    var m = txt.match(/(\\d{1,2}:\\d{2}(?::\\d{2})?)\\s*\\/\\s*(\\d{1,2}:\\d{2}(?::\\d{2})?)/);"
                    "    if (m) {"
                    "      var c = parseT(m[1]), d = parseT(m[2]);"
                    "      if (c >= 0 && d > 1) {"
                    "        if (st.lastCur >= 0 && c !== st.lastCur && Math.abs(c - st.lastCur) <= 5) {"
                    "          cur = c; dur = d; break;"
                    "        }"
                    "        if (c > bestMax || (c === bestMax && d > dur)) {"
                    "          bestMax = c; cur = c; dur = d;"
                    "        }"
                    "      }"
                    "    }"
                    "  }"
                    "  if (cur < 0) {"
                    "    var aud = document.querySelector('audio');"
                    "    if (aud && isFinite(aud.currentTime)) {"
                    "      cur = aud.currentTime;"
                    "      dur = isFinite(aud.duration) && aud.duration > 1 ? aud.duration : 0;"
                    "      return JSON.stringify({ p: cur, d: dur, pl: !aud.paused });"
                    "    }"
                    "    return '';"
                    "  }"
                    "  var finePos = -1;"
                    "  var sl = document.querySelector('[role=\"slider\"][aria-valuenow], input[type=\"range\"]');"
                    "  if (sl) {"
                    "    var vn = parseFloat(sl.getAttribute('aria-valuenow') || sl.value || '');"
                    "    var vm = parseFloat(sl.getAttribute('aria-valuemax') || sl.max || '');"
                    "    if (isFinite(vn) && isFinite(vm) && vm > 0) {"
                    "      var est = (vm <= 1.01) ? (vn * dur) : ((vm <= 100.1 && dur > 105) ? (vn / 100 * dur) : (vn / vm * dur));"
                    "      if (isFinite(est) && Math.abs(est - cur) <= 2.5) finePos = est;"
                    "    }"
                    "  }"
                    "  var now = performance.now();"
                    "  if (cur !== st.lastCur) {"
                    "    st.moving = (st.lastCur >= 0 && cur > st.lastCur && (cur - st.lastCur) <= 3);"
                    "    st.lastCur = cur;"
                    "    st.lastTs = now;"
                    "  } else if (now - st.lastTs > 1600) {"
                    "    st.moving = false;"
                    "  }"
                    "  var pos = (finePos >= 0) ? finePos : (cur + (st.moving ? Math.min(Math.max((now - st.lastTs) / 1000, 0), 0.95) : 0));"
                    "  return JSON.stringify({ p: pos, d: dur });"
                    "})()";

                int reqId = 1;
                double lastSentPos = -10.0;
                while (bridge->alive.load(std::memory_order_acquire) &&
                       bridge->cdpEnabled.load(std::memory_order_acquire)) {
                    nlohmann::json cmd = {
                        { "id", reqId++ },
                        { "method", "Runtime.evaluate" },
                        { "params", { { "expression", kEvalExpr }, { "returnByValue", true } } }
                    };
                    std::string payload = cmd.dump();
                    if (WinHttpWebSocketSend(
                            hWs, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                            payload.data(), static_cast<DWORD>(payload.size())) != NO_ERROR) {
                        break;
                    }

                    std::string resp;
                    char buf[4096];
                    WINHTTP_WEB_SOCKET_BUFFER_TYPE bufType = WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE;
                    bool recvOk = true;
                    while (true) {
                        DWORD rd = 0;
                        if (WinHttpWebSocketReceive(hWs, buf, sizeof(buf), &rd, &bufType) != NO_ERROR) {
                            recvOk = false;
                            break;
                        }
                        if (bufType == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
                            recvOk = false;
                            break;
                        }
                        resp.append(buf, rd);
                        if (bufType == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE || resp.size() > 65536) {
                            break;
                        }
                    }
                    if (!recvOk) {
                        break;
                    }

                    try {
                        auto j = nlohmann::json::parse(resp);
                        if (j.contains("result") && j["result"].contains("result") &&
                            j["result"]["result"].contains("value") && j["result"]["result"]["value"].is_string()) {
                            std::string valStr = j["result"]["result"]["value"].get<std::string>();
                            if (!valStr.empty()) {
                                auto vj = nlohmann::json::parse(valStr);
                                double p = vj.value("p", -1.0);
                                double d = vj.value("d", 0.0);
                                if (p >= 0.0) {
                                    bool hasPl = vj.contains("pl") && vj["pl"].is_boolean();
                                    bool pl = hasPl ? vj["pl"].get<bool>() : false;
                                    if (std::abs(p - lastSentPos) > 0.03) {
                                        lastSentPos = p;
                                        {
                                            std::lock_guard<std::mutex> lock(bridge->mtx);
                                            bridge->cdpPosSec = p;
                                            bridge->cdpDurSec = d;
                                            bridge->cdpHasPlaying = hasPl;
                                            bridge->cdpIsPlaying = pl;
                                            bridge->cdpProgressDirty = true;
                                        }
                                        if (bridge->notifyHwnd && bridge->alive.load(std::memory_order_acquire)) {
                                            PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 0, 0);
                                        }
                                    }
                                }
                            }
                        }
                    } catch (...) {
                    }

                    Sleep(80);
                }
                WinHttpWebSocketClose(hWs, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
                WinHttpCloseHandle(hWs);
            }
            if (hWsConn) WinHttpCloseHandle(hWsConn);
            WinHttpCloseHandle(hWsSess);
            for (int k = 0; k < 10 &&
                 bridge->alive.load(std::memory_order_acquire) &&
                 bridge->cdpEnabled.load(std::memory_order_acquire); ++k) {
                Sleep(100);
            }
        }
    });
}

void MediaService::Shutdown() {
    if (m_fgHook) {
        UnhookWinEvent(m_fgHook);
        m_fgHook = nullptr;
    }
    if (g_activeMediaService == this) {
        g_activeMediaService = nullptr;
    }
    if (m_bridge) {
        m_bridge->alive.store(false, std::memory_order_release);
        m_bridge->cdpEnabled.store(false, std::memory_order_release);
    }
    StopNcmCdpSyncThread();
    m_timelineRevoker.revoke();
    m_mediaPropsRevoker.revoke();
    m_playbackInfoRevoker.revoke();
    m_sessionsChangedRevoker.revoke();
    m_sessionChangedRevoker.revoke();
    m_currentSession = nullptr;
    m_sessionManager = nullptr;
    m_bridge.reset();

    m_coverBitmap.Reset();
    m_decodeContext.Reset();
    m_lastCoverBgra.clear();
    m_lastCoverW = 0;
    m_lastCoverH = 0;
    m_lastCoverHasAccent = false;
    m_lyrics.clear();
    m_lastLyricTrackKey.clear();
    m_state = {};
    m_syntheticTimeline = false;
    m_lastSmtcPlaying = false;
    m_hasLastSmtcPlaying = false;
    m_lastSmtcPosTicks = -1;
    m_lastCdpPosSec = -1.0;
    m_lastUserToggleMs = 0;
    m_listeners.clear();
    m_graphics = nullptr;
    m_hostHwnd = nullptr;
}

void MediaService::SetOnlineLyricsEnabled(bool enabled) {
    m_onlineLyricsEnabled = enabled;
    if (m_state.hasSession && !m_state.title.empty()) {
        m_lastLyricTrackKey.clear();
        FetchLyricsAsync(m_state.title, m_state.artist);
    } else if (!enabled) {
        m_lyrics.clear();
        m_lastLyricTrackKey.clear();
        NotifyListeners();
    }
}

void MediaService::SetLyricsWhitelistBrowsers(bool enabled) {
    if (m_lyricsWhitelistBrowsers == enabled) return;
    m_lyricsWhitelistBrowsers = enabled;
    if (m_state.hasSession && !m_state.title.empty()) {
        m_lastLyricTrackKey.clear();
        FetchLyricsAsync(m_state.title, m_state.artist);
    }
}

void MediaService::SetLyricsShowTranslation(bool enabled) {
    if (m_lyricsShowTranslation == enabled) return;
    m_lyricsShowTranslation = enabled;
    NotifyListeners();
}

void MediaService::SetLyricsOffsetMs(int offsetMs) {
    m_lyricsOffsetMs = std::clamp(offsetMs, -5000, 5000);
    NotifyListeners();
}

int MediaService::ClearLyricsCache() {
    int removed = 0;
    std::error_code ec;
    const auto dir = AppPaths::GetLyricsCacheDir();
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        if (e.is_regular_file(ec) && std::filesystem::remove(e.path(), ec)) {
            ++removed;
        }
    }
    return removed;
}

void MediaService::ForceRefetchLyrics() {
    if (m_state.hasSession && !m_state.title.empty()) {
        m_lastLyricTrackKey.clear();
        FetchLyricsAsync(m_state.title, m_state.artist, true);
    }
}

void MediaService::OnDeviceLost() {
    m_coverBitmap.Reset();
    m_state.coverBitmap = nullptr;
    m_decodeContext.Reset();
}

void MediaService::OnDeviceRestored() {
    if (!m_graphics) {
        return;
    }
    if (m_graphics->CreateD2DDeviceContext(m_decodeContext) && !m_lastCoverBgra.empty() && m_lastCoverW > 0 && m_lastCoverH > 0) {
        UploadDecodedCover(m_lastCoverBgra, m_lastCoverW, m_lastCoverH, m_lastCoverAccent, m_lastCoverHasAccent);
    }
    NotifyListeners();
}

void MediaService::AddListener(void* token, std::function<void()> callback) {
    RemoveListener(token);
    m_listeners.emplace_back(token, std::move(callback));
}

void MediaService::RemoveListener(void* token) {
    m_listeners.erase(
        std::remove_if(m_listeners.begin(), m_listeners.end(), [token](const auto& pair) {
            return pair.first == token;
        }),
        m_listeners.end());
}

void MediaService::NotifyListeners() {
    auto copy = m_listeners;
    for (const auto& [tok, cb] : copy) {
        if (cb) {
            cb();
        }
    }
}

double MediaService::CurrentPositionSec() const {
    if (!m_state.hasTimeline || m_state.durationSec <= 0.0) {
        return 0.0;
    }
    if (!m_state.isPlaying) {
        return std::clamp(m_state.anchorPosSec, 0.0, m_state.durationSec);
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    double elapsed = (m_qpcFreq.QuadPart > 0)
        ? static_cast<double>(now.QuadPart - m_state.anchorQpc) / static_cast<double>(m_qpcFreq.QuadPart)
        : 0.0;
    const double rate = std::clamp(m_playbackRate, 0.25, 4.0);
    return std::clamp(m_state.anchorPosSec + std::max(0.0, elapsed) * rate, 0.0, m_state.durationSec);
}

bool MediaService::GetCurrentLyric(double posSec, std::wstring& outText, double& outSecondsToNext) const {
    outText.clear();
    outSecondsToNext = -1.0;
    if (m_lyrics.empty()) {
        return false;
    }
    posSec += static_cast<double>(m_lyricsOffsetMs) / 1000.0;

    auto it = std::upper_bound(m_lyrics.begin(), m_lyrics.end(), posSec, [](double t, const LyricLine& line) {
        return t < line.timeSec;
    });

    if (it != m_lyrics.end()) {
        outSecondsToNext = std::max(0.05, it->timeSec - posSec);
    }
    if (it == m_lyrics.begin()) {
        return false;
    }
    --it;
    outText = it->text;
    return !outText.empty();
}

bool MediaService::GetLyricWindow(
    double posSec,
    std::wstring& outPrev,
    std::wstring& outCurr,
    std::wstring& outNext,
    int& outCurrIndex,
    double& outSecondsToNext) const
{
    outPrev.clear();
    outCurr.clear();
    outNext.clear();
    outCurrIndex = -1;
    outSecondsToNext = -1.0;
    if (m_lyrics.empty()) {
        return false;
    }

    auto it = std::upper_bound(m_lyrics.begin(), m_lyrics.end(), posSec, [](double t, const LyricLine& line) {
        return t < line.timeSec;
    });

    if (it != m_lyrics.end()) {
        outSecondsToNext = std::max(0.05, it->timeSec - posSec);
    }
    if (it == m_lyrics.begin()) {
        // 尚未到第一句歌词，预展示下一句作为预览
        outNext = m_lyrics[0].text;
        return false;
    }
    --it;
    const ptrdiff_t idx = std::distance(m_lyrics.begin(), it);
    outCurrIndex = static_cast<int>(idx);
    outCurr = it->text;
    if (idx > 0) {
        outPrev = m_lyrics[static_cast<size_t>(idx - 1)].text;
    }
    if (static_cast<size_t>(idx + 1) < m_lyrics.size()) {
        outNext = m_lyrics[static_cast<size_t>(idx + 1)].text;
    }
    return !outCurr.empty();
}

bool MediaService::GetLyricTiming(
    double posSec,
    std::wstring& outCurr,
    std::wstring& outNext,
    int& outCurrIndex,
    double& outLineProgress,
    std::wstring* outCurrTranslation) const
{
    outCurr.clear();
    outNext.clear();
    if (outCurrTranslation) outCurrTranslation->clear();
    outCurrIndex = -1;
    outLineProgress = 0.0;
    if (m_lyrics.empty()) {
        return false;
    }
    posSec += static_cast<double>(m_lyricsOffsetMs) / 1000.0;

    auto it = std::upper_bound(m_lyrics.begin(), m_lyrics.end(), posSec, [](double t, const LyricLine& line) {
        return t < line.timeSec;
    });

    if (it == m_lyrics.begin()) {
        outNext = m_lyrics[0].text;
        return false;
    }

    --it;
    const size_t idx = static_cast<size_t>(std::distance(m_lyrics.begin(), it));
    outCurrIndex = static_cast<int>(idx);
    outCurr = it->text;
    if (outCurrTranslation && m_lyricsShowTranslation) {
        *outCurrTranslation = it->translation;
    }

    const double startSec = it->timeSec;
    double endSec = startSec + 4.5;
    if (idx + 1 < m_lyrics.size()) {
        outNext = m_lyrics[idx + 1].text;
        endSec = m_lyrics[idx + 1].timeSec;
    } else if (m_state.durationSec > startSec + 0.5) {
        endSec = m_state.durationSec;
    }
    const double span = std::max(0.4, endSec - startSec);
    outLineProgress = std::clamp((posSec - startSec) / span, 0.0, 1.0);
    return !outCurr.empty();
}

bool MediaService::GetLyricStage5(
    double posSec,
    std::wstring outLines[5],
    int& outCurrIndex,
    double& outLineProgress) const
{
    for (int i = 0; i < 5; ++i) {
        outLines[i].clear();
    }
    outCurrIndex = -1;
    outLineProgress = 0.0;
    if (m_lyrics.empty()) {
        return false;
    }

    auto it = std::upper_bound(m_lyrics.begin(), m_lyrics.end(), posSec, [](double t, const LyricLine& line) {
        return t < line.timeSec;
    });

    if (it == m_lyrics.begin()) {
        // 前奏期：将首两句放在预告位
        if (m_lyrics.size() >= 1) outLines[3] = m_lyrics[0].text;
        if (m_lyrics.size() >= 2) outLines[4] = m_lyrics[1].text;
        return false;
    }

    --it;
    const ptrdiff_t idx = std::distance(m_lyrics.begin(), it);
    outCurrIndex = static_cast<int>(idx);

    for (int offset = -2; offset <= 2; ++offset) {
        const ptrdiff_t k = idx + offset;
        if (k >= 0 && static_cast<size_t>(k) < m_lyrics.size()) {
            outLines[offset + 2] = m_lyrics[static_cast<size_t>(k)].text;
        }
    }

    const double startSec = it->timeSec;
    double endSec = startSec + 4.5;
    if (static_cast<size_t>(idx + 1) < m_lyrics.size()) {
        endSec = m_lyrics[static_cast<size_t>(idx + 1)].timeSec;
    } else if (m_state.durationSec > startSec + 0.5) {
        endSec = m_state.durationSec;
    }
    const double span = std::max(0.4, endSec - startSec);
    outLineProgress = std::clamp((posSec - startSec) / span, 0.0, 1.0);
    return !outLines[2].empty();
}

void MediaService::InitSmtcAsync() {
    auto bridge = m_bridge;
    if (!bridge) {
        return;
    }

    try {
        auto op = wmc::GlobalSystemMediaTransportControlsSessionManager::RequestAsync();
        // 严禁在 WinRT 回调线程捕获裸 this 直接写 m_sessionManager / revoker，转交主线程 OnHostMessage 绑定
        op.Completed([bridge](auto const& asyncOp, winrt::Windows::Foundation::AsyncStatus status) {
            if (status != winrt::Windows::Foundation::AsyncStatus::Completed ||
                !bridge->alive.load(std::memory_order_acquire)) {
                return;
            }
            try {
                auto mgr = asyncOp.GetResults();
                if (!mgr || !bridge->alive.load(std::memory_order_acquire)) {
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(bridge->mtx);
                    bridge->pendingSessionManager = mgr;
                    bridge->hasPendingSessionManager = true;
                }
                if (bridge->notifyHwnd) {
                    PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 1, 0);
                }
            } catch (...) {
            }
        });
    } catch (...) {
    }
}

void CALLBACK MediaService::ForegroundWinEventProc(
    HWINEVENTHOOK /*hWinEventHook*/, DWORD event, HWND hwnd,
    LONG /*idObject*/, LONG /*idChild*/, DWORD /*dwEventThread*/, DWORD /*dwmsEventTime*/)
{
    if (event == EVENT_SYSTEM_FOREGROUND && g_activeMediaService && hwnd) {
        g_activeMediaService->OnForegroundWindowChanged(hwnd);
    }
}

void MediaService::OnForegroundWindowChanged(HWND hwnd) {
    // 若用户通过切换媒体源主动锁定了播放器（如网易云），切去浏览器/其他窗口时绝不抢走锁定源
    if (!m_sessionManager || !hwnd || !m_pinnedAppId.empty()) {
        return;
    }
    const std::wstring fgStem = GetExeStemFromHwnd(hwnd);
    if (fgStem.empty()) {
        return;
    }
    try {
        std::wstring curAppId = m_currentSession ? std::wstring(m_currentSession.SourceAppUserModelId().c_str()) : L"";
        if (!curAppId.empty() && AppIdMatchesExeStem(curAppId, fgStem)) {
            return;
        }
        auto sessions = m_sessionManager.GetSessions();
        for (uint32_t i = 0; i < sessions.Size(); ++i) {
            auto s = sessions.GetAt(i);
            if (!s) continue;
            std::wstring appId(s.SourceAppUserModelId().c_str());
            if (AppIdMatchesExeStem(appId, fgStem)) {
                AttachSession(s);
                return;
            }
        }
    } catch (...) {
    }
}

void MediaService::AttachCurrentSession() {
    if (!m_sessionManager || !m_bridge) {
        return;
    }

    wmc::GlobalSystemMediaTransportControlsSession best{ nullptr };
    try {
        auto sessions = m_sessionManager.GetSessions();

        // 0. 若用户手动锁定了媒体源且该会话仍然存活，优先保持锁定源
        if (!m_pinnedAppId.empty()) {
            for (uint32_t i = 0; i < sessions.Size(); ++i) {
                auto s = sessions.GetAt(i);
                if (!s) continue;
                if (std::wstring(s.SourceAppUserModelId().c_str()) == m_pinnedAppId) {
                    best = s;
                    break;
                }
            }
            if (!best) {
                m_pinnedAppId.clear();
            }
        }

        // 1. 匹配当前前台窗口
        if (!best) {
            const std::wstring fgStem = GetExeStemFromHwnd(GetForegroundWindow());
            if (!fgStem.empty()) {
                for (uint32_t i = 0; i < sessions.Size(); ++i) {
                    auto s = sessions.GetAt(i);
                    if (!s) continue;
                    if (AppIdMatchesExeStem(s.SourceAppUserModelId().c_str(), fgStem)) {
                        best = s;
                        break;
                    }
                }
            }
        }
        // 2. 否则选正在 Playing 的会话
        if (!best) {
            for (uint32_t i = 0; i < sessions.Size(); ++i) {
                auto s = sessions.GetAt(i);
                if (!s) continue;
                if (auto pi = s.GetPlaybackInfo()) {
                    if (pi.PlaybackStatus() == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing) {
                        best = s;
                        break;
                    }
                }
            }
        }
        // 3. 回退默认 CurrentSession
        if (!best) {
            best = m_sessionManager.GetCurrentSession();
        }
    } catch (...) {
        best = nullptr;
    }

    AttachSession(best);
}

void MediaService::AttachSession(wmc::GlobalSystemMediaTransportControlsSession const& targetSession) {
    m_timelineRevoker.revoke();
    m_mediaPropsRevoker.revoke();
    m_playbackInfoRevoker.revoke();
    m_currentSession = targetSession;
    m_lastSmtcPlaying = false;
    m_hasLastSmtcPlaying = false;
    m_lastSmtcPosTicks = -1;

    if (!m_currentSession) {
        m_state = {};
        m_syntheticTimeline = false;
        m_coverBitmap.Reset();
        m_lastCoverBgra.clear();
        m_lastCoverW = 0;
        m_lastCoverH = 0;
        m_lastCoverHasAccent = false;
        m_lyrics.clear();
        m_lastLyricTrackKey.clear();
        NotifyListeners();
        return;
    }

    auto bridge = m_bridge;
    try {
        m_mediaPropsRevoker = m_currentSession.MediaPropertiesChanged(
            winrt::auto_revoke,
            [bridge](auto const&, auto const&) {
                if (!bridge->alive.load(std::memory_order_acquire)) {
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(bridge->mtx);
                    bridge->mediaQueryNeeded = true;
                }
                if (bridge->notifyHwnd) {
                    PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 0, 0);
                }
            });

        m_playbackInfoRevoker = m_currentSession.PlaybackInfoChanged(
            winrt::auto_revoke,
            [bridge](wmc::GlobalSystemMediaTransportControlsSession const& sender, auto const&) {
                if (!bridge->alive.load(std::memory_order_acquire)) {
                    return;
                }
                try {
                    auto info = sender.GetPlaybackInfo();
                    bool playing = info &&
                                   info.PlaybackStatus() == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                    {
                        std::lock_guard<std::mutex> lock(bridge->mtx);
                        bridge->hasSession = true;
                        bridge->isPlaying = playing;
                        bridge->playbackDirty = true;
                        bridge->timelineDirty = true;
                    }
                    if (bridge->notifyHwnd) {
                        PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 0, 0);
                    }
                } catch (...) {
                }
            });

        m_timelineRevoker = m_currentSession.TimelinePropertiesChanged(
            winrt::auto_revoke,
            [bridge](auto const&, auto const&) {
                if (!bridge->alive.load(std::memory_order_acquire)) {
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(bridge->mtx);
                    bridge->timelineDirty = true;
                }
                if (bridge->notifyHwnd) {
                    PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 0, 0);
                }
            });
    } catch (...) {
    }

    RefreshTimelineFromSession();
    QuerySessionMediaAsync();
}

void MediaService::RefreshTimelineFromSession() {
    if (!m_currentSession) {
        m_state.hasTimeline = false;
        m_state.durationSec = 0.0;
        m_state.anchorPosSec = 0.0;
        return;
    }
    try {
        auto tl = m_currentSession.GetTimelineProperties();
        if (!tl) {
            m_state.hasTimeline = false;
            return;
        }
        int64_t startTicks = tl.StartTime().count();
        int64_t endTicks = tl.EndTime().count();
        int64_t posTicks = tl.Position().count();
        double dur = static_cast<double>(endTicks - startTicks) / 10000000.0;
        if (dur > 1.0) {
            m_syntheticTimeline = false;
            m_state.hasTimeline = true;
            m_state.startTimeTicks = startTicks;
            m_state.durationSec = dur;
            double basePosSec = static_cast<double>(posTicks - startTicks) / 10000000.0;

            // 结合 SMTC LastUpdatedTime 补偿上报延迟，确保 120Hz/240Hz 本地插值与真实播放毫秒级对齐
            if (m_state.isPlaying) {
                try {
                    const auto lastUpdated = tl.LastUpdatedTime();
                    const auto nowTime = winrt::clock::now();
                    if (lastUpdated.time_since_epoch().count() > 0 && nowTime > lastUpdated) {
                        const double ageSec = std::chrono::duration<double>(nowTime - lastUpdated).count();
                        if (ageSec > 0.0 && ageSec < 300.0) {
                            basePosSec += ageSec;
                        }
                    }
                } catch (...) {
                }
            }

            m_state.anchorPosSec = std::clamp(basePosSec, 0.0, dur);
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            m_state.anchorQpc = now.QuadPart;
        } else if (!m_syntheticTimeline) {
            m_state.hasTimeline = false;
            m_state.durationSec = 0.0;
            m_state.anchorPosSec = 0.0;
        }
    } catch (...) {
        m_state.hasTimeline = false;
    }
}

void MediaService::QuerySessionMediaAsync() {
    if (!m_currentSession || !m_bridge) {
        return;
    }

    auto bridge = m_bridge;
    auto session = m_currentSession;

    try {
        bool playing = false;
        if (auto info = session.GetPlaybackInfo()) {
            playing = info.PlaybackStatus() == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
        }

        auto propsOp = session.TryGetMediaPropertiesAsync();
        propsOp.Completed([bridge, playing](auto const& asyncOp, winrt::Windows::Foundation::AsyncStatus status) {
            if (status != winrt::Windows::Foundation::AsyncStatus::Completed ||
                !bridge->alive.load(std::memory_order_acquire)) {
                return;
            }
            try {
                auto props = asyncOp.GetResults();
                if (!props) {
                    return;
                }
                std::wstring title(props.Title().c_str());
                std::wstring artist(props.Artist().c_str());
                if (title.empty()) {
                    title = L"未知曲目";
                }
                if (artist.empty()) {
                    artist = L"未知艺术家";
                }

                auto thumbRef = props.Thumbnail();
                if (!thumbRef) {
                    {
                        std::lock_guard<std::mutex> lock(bridge->mtx);
                        bridge->hasSession = true;
                        bridge->isPlaying = playing;
                        bridge->playbackDirty = true;
                        bridge->title = std::move(title);
                        bridge->artist = std::move(artist);
                        bridge->coverBgra.clear();
                        bridge->coverW = 0;
                        bridge->coverH = 0;
                        bridge->coverHasAccent = false;
                        bridge->coverDirty = true;
                        bridge->timelineDirty = true;
                    }
                    if (bridge->notifyHwnd) {
                        PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 0, 0);
                    }
                    return;
                }

                {
                    std::lock_guard<std::mutex> lock(bridge->mtx);
                    bridge->hasSession = true;
                    bridge->isPlaying = playing;
                    bridge->playbackDirty = true;
                    bridge->title = std::move(title);
                    bridge->artist = std::move(artist);
                    bridge->timelineDirty = true;
                }
                if (bridge->notifyHwnd) {
                    PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 0, 0);
                }

                auto streamOp = thumbRef.OpenReadAsync();
                streamOp.Completed([bridge](auto const& sOp, winrt::Windows::Foundation::AsyncStatus sStatus) {
                    if (sStatus != winrt::Windows::Foundation::AsyncStatus::Completed ||
                        !bridge->alive.load(std::memory_order_acquire)) {
                        return;
                    }
                    try {
                        auto stream = sOp.GetResults();
                        if (!stream) {
                            return;
                        }
                        uint64_t size64 = stream.Size();
                        if (size64 == 0 || size64 > 8 * 1024 * 1024) {
                            return;
                        }
                        uint32_t size = static_cast<uint32_t>(size64);
                        wss::DataReader reader(stream.GetInputStreamAt(0));
                        auto loadOp = reader.LoadAsync(size);
                        loadOp.Completed([bridge, reader](auto const& lOp, winrt::Windows::Foundation::AsyncStatus lStatus) {
                            if (lStatus != winrt::Windows::Foundation::AsyncStatus::Completed ||
                                !bridge->alive.load(std::memory_order_acquire)) {
                                return;
                            }
                            try {
                                uint32_t loaded = lOp.GetResults();
                                if (loaded == 0) {
                                    return;
                                }
                                std::vector<uint8_t> bytes(loaded);
                                reader.ReadBytes(bytes);

                                // 使用共享线程池完成 WIC 解码与封面主色提取，消除 detached 线程竞争
                                WorkerPool::Instance().Post([bridge, rawBytes = std::move(bytes)]() {
                                    if (!bridge->alive.load(std::memory_order_acquire)) {
                                        return;
                                    }
                                    std::vector<uint8_t> bgra;
                                    UINT w = 0;
                                    UINT h = 0;
                                    D2D1_COLOR_F accent = D2D1::ColorF(0.45f, 0.72f, 1.0f, 1.0f);
                                    bool hasAccent = false;
                                    DecodeCoverOnWorker(rawBytes, bgra, w, h, accent, hasAccent);
                                    if (!bridge->alive.load(std::memory_order_acquire)) {
                                        return;
                                    }
                                    {
                                        std::lock_guard<std::mutex> lock(bridge->mtx);
                                        bridge->coverBgra = std::move(bgra);
                                        bridge->coverW = w;
                                        bridge->coverH = h;
                                        bridge->coverAccent = accent;
                                        bridge->coverHasAccent = hasAccent;
                                        bridge->coverDirty = true;
                                    }
                                    if (bridge->notifyHwnd) {
                                        PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 0, 0);
                                    }
                                });
                            } catch (...) {
                            }
                        });
                    } catch (...) {
                    }
                });
            } catch (...) {
            }
        });
    } catch (...) {
    }
}

std::vector<LyricLine> MediaService::ParseLrc(const std::string& lrcUtf8) {
    return lg::ParseLrcContent(lrcUtf8);
}

void MediaService::MergeTranslationLrc(std::vector<LyricLine>& baseLyrics, const std::string& tlyricUtf8) {
    lg::MergeLrcTranslation(baseLyrics, tlyricUtf8);
}

bool MediaService::IsLyricsEligibleSession() const {
    if (!m_currentSession) {
        return false;
    }
    std::wstring appId;
    try {
        appId = ToLowerWide(m_currentSession.SourceAppUserModelId().c_str());
    } catch (...) {
        return false;
    }
    if (appId.empty()) {
        return false;
    }
    // 开启白名单模式时允许浏览器音乐网页（Spotify Web / 网易云网页 / Apple Music Web）与本地播放器显示歌词，仅屏蔽明确短视频
    const std::wstring titleLow = ToLowerWide(m_state.title);
    if (titleLow.find(L"抖音") != std::wstring::npos ||
        titleLow.find(L"bilibili") != std::wstring::npos ||
        titleLow.find(L"哔哩哔哩") != std::wstring::npos ||
        titleLow.find(L"youtube") != std::wstring::npos) {
        return false;
    }
    if (m_lyricsWhitelistBrowsers) {
        static const wchar_t* kVideoOnlyApps[] = {
            L"douyin", L"tiktok", L"bilibili", L"iqiyi", L"qiyi", L"youku", L"qqlive", L"tencentvideo"
        };
        for (const wchar_t* kw : kVideoOnlyApps) {
            if (appId.find(kw) != std::wstring::npos) return false;
        }
        return true;
    }
    static const wchar_t* kNonMusicApps[] = {
        L"chrome", L"msedge", L"firefox", L"brave", L"opera", L"vivaldi", L"arc",
        L"360se", L"360chrome", L"qqbrowser", L"quark", L"ucbrowser", L"sogouexplorer",
        L"douyin", L"tiktok", L"bilibili", L"iqiyi", L"qiyi", L"youku", L"qqlive",
        L"tencentvideo", L"vlc", L"mpv", L"potplayer", L"kodi", L"movies", L"video"
    };
    for (const wchar_t* kw : kNonMusicApps) {
        if (appId.find(kw) != std::wstring::npos) {
            return false;
        }
    }
    return true;
}

void MediaService::FetchLyricsAsync(const std::wstring& title, const std::wstring& artist, bool bypassCache) {
    if (!m_bridge || title.empty() || title == L"未在播放媒体") {
        return;
    }
    if (!IsLyricsEligibleSession()) {
        m_lyrics.clear();
        m_lastLyricTrackKey.clear();
        return;
    }

    std::wstring trackKey = artist + L" - " + title;
    if (!bypassCache && trackKey == m_lastLyricTrackKey) {
        return;
    }
    m_lastLyricTrackKey = trackKey;
    m_lyrics.clear();

    auto bridge = m_bridge;
    const uint64_t myGen = ++m_lyricFetchGen;
    bridge->activeLyricGen.store(myGen, std::memory_order_release);
    const bool allowOnline = m_onlineLyricsEnabled;
    const double hintDurSec = m_state.durationSec;

    WorkerPool::Instance().Post([bridge, myGen, trackKey, title, artist, allowOnline, bypassCache, hintDurSec]() {
        if (!bridge->alive.load(std::memory_order_acquire) ||
            bridge->activeLyricGen.load(std::memory_order_acquire) != myGen) {
            return;
        }
        std::wstring cacheFile = MakeLyricsCacheFilePath(trackKey);
        std::wstring transCacheFile = cacheFile + L".tlrc";
        std::string syncedLrc;
        std::string transLrc;

        // 1. 优先读取本地歌词与双语翻译缓存
        if (!bypassCache) {
            std::ifstream ifs(std::filesystem::path(cacheFile), std::ios::binary);
            if (ifs.is_open()) {
                std::ostringstream oss;
                oss << ifs.rdbuf();
                syncedLrc = oss.str();
            }
            std::ifstream tfs(std::filesystem::path(transCacheFile), std::ios::binary);
            if (tfs.is_open()) {
                std::ostringstream toss;
                toss << tfs.rdbuf();
                transLrc = toss.str();
            }
        }

        // 2. 在线拉取：网易云（带 tv=1 双语 + 歌名/歌手/时长加权打分）-> 回退 LRCLIB
        double fetchedDurationSec = 0.0;
        if (syncedLrc.empty() && allowOnline) {
            std::string qArtist = UrlEncodeUtf8(ConfigManager::WideToUtf8(artist));
            std::string targetTitleUtf8 = ConfigManager::WideToUtf8(title);
            std::string targetArtistUtf8 = ConfigManager::WideToUtf8(artist);

            auto tryNcmSearch = [&](const std::wstring& searchTitle) {
                if (bridge->activeLyricGen.load(std::memory_order_acquire) != myGen) return;
                std::string qt = UrlEncodeUtf8(ConfigManager::WideToUtf8(searchTitle));
                std::wstring ncmSearchPath = ConfigManager::Utf8ToWide(
                    "/api/search/get?s=" + qt + "%20" + qArtist + "&type=1&limit=6");
                std::string ncmResp = HttpGetHttps(L"music.163.com", ncmSearchPath, L"Referer: https://music.163.com/\r\n");
                if (ncmResp.empty()) return;
                try {
                    auto j = nlohmann::json::parse(ncmResp);
                    if (!j.contains("result") || !j["result"].contains("songs") || !j["result"]["songs"].is_array()) {
                        return;
                    }
                    struct ScoredSong { int64_t id = 0; double durSec = 0.0; int score = 0; };
                    std::vector<ScoredSong> cands;
                    for (const auto& song : j["result"]["songs"]) {
                        int64_t songId = song.value("id", int64_t{ 0 });
                        if (songId <= 0) continue;
                        double durSec = song.value("duration", 0.0) / 1000.0;
                        std::string sName = song.value("name", "");
                        int score = 0;
                        if (sName == targetTitleUtf8) score += 30;
                        else if (sName.find(targetTitleUtf8) != std::string::npos) score += 15;
                        if (sName.find("Live") == std::string::npos &&
                            sName.find("伴奏") == std::string::npos &&
                            sName.find("Remix") == std::string::npos) {
                            score += 10;
                        }
                        if (song.contains("artists") && song["artists"].is_array() && !targetArtistUtf8.empty()) {
                            for (const auto& ar : song["artists"]) {
                                std::string arName = ar.value("name", "");
                                if (!arName.empty() && targetArtistUtf8.find(arName) != std::string::npos) {
                                    score += 20;
                                    break;
                                }
                            }
                        }
                        if (hintDurSec > 15.0 && durSec > 15.0) {
                            const double diff = std::fabs(durSec - hintDurSec);
                            if (diff <= 3.0) score += 25;
                            else if (diff <= 8.0) score += 12;
                            else if (diff > 25.0) score -= 15;
                        }
                        cands.push_back(ScoredSong{ songId, durSec, score });
                    }
                    std::sort(cands.begin(), cands.end(), [](const ScoredSong& a, const ScoredSong& b) {
                        return a.score > b.score;
                    });
                    for (const auto& cs : cands) {
                        if (bridge->activeLyricGen.load(std::memory_order_acquire) != myGen) return;
                        if (fetchedDurationSec <= 15.0 && cs.durSec > 15.0) {
                            fetchedDurationSec = cs.durSec;
                        }
                        std::wstring lrcPath = L"/api/song/lyric?id=" + std::to_wstring(cs.id) + L"&lv=1&tv=1";
                        std::string lrcResp = HttpGetHttps(L"music.163.com", lrcPath, L"Referer: https://music.163.com/\r\n");
                        if (lrcResp.empty()) continue;
                        auto lj = nlohmann::json::parse(lrcResp);
                        if (lj.contains("lrc") && lj["lrc"].contains("lyric") && lj["lrc"]["lyric"].is_string()) {
                            std::string cand = lj["lrc"]["lyric"].get<std::string>();
                            if (cand.size() > 20) {
                                syncedLrc = std::move(cand);
                                if (cs.durSec > 15.0) fetchedDurationSec = cs.durSec;
                                if (lj.contains("tlyric") && lj["tlyric"].contains("lyric") && lj["tlyric"]["lyric"].is_string()) {
                                    std::string tc = lj["tlyric"]["lyric"].get<std::string>();
                                    if (tc.size() > 10) transLrc = std::move(tc);
                                }
                                break;
                            }
                        }
                    }
                } catch (...) {
                }
            };

            tryNcmSearch(title);
            const std::wstring cleanTitle = StripTitleBrackets(title);
            if (syncedLrc.empty() && cleanTitle != title) {
                tryNcmSearch(cleanTitle);
            }

            // 2b. 兜底回退 LRCLIB
            if ((syncedLrc.empty() || fetchedDurationSec <= 15.0) &&
                bridge->activeLyricGen.load(std::memory_order_acquire) == myGen) {
                std::string qCleanTrack = UrlEncodeUtf8(ConfigManager::WideToUtf8(cleanTitle));
                std::wstring pathGet = ConfigManager::Utf8ToWide("/api/get?track_name=" + qCleanTrack + "&artist_name=" + qArtist);
                std::string resp = HttpGetHttps(L"lrclib.net", pathGet);
                if (!resp.empty()) {
                    try {
                        auto j = nlohmann::json::parse(resp);
                        if (fetchedDurationSec <= 15.0 && j.contains("duration") && j["duration"].is_number()) {
                            double d = j["duration"].get<double>();
                            if (d > 15.0) fetchedDurationSec = d;
                        }
                        if (syncedLrc.empty() && j.contains("syncedLyrics") && j["syncedLyrics"].is_string()) {
                            syncedLrc = j["syncedLyrics"].get<std::string>();
                        }
                    } catch (...) {
                    }
                }
            }

            if ((syncedLrc.empty() || fetchedDurationSec <= 15.0) &&
                bridge->activeLyricGen.load(std::memory_order_acquire) == myGen) {
                std::string qCleanTrack = UrlEncodeUtf8(ConfigManager::WideToUtf8(cleanTitle));
                std::wstring pathSearch = ConfigManager::Utf8ToWide("/api/search?q=" + qCleanTrack + "%20" + qArtist);
                std::string sResp = HttpGetHttps(L"lrclib.net", pathSearch);
                if (!sResp.empty()) {
                    try {
                        auto arr = nlohmann::json::parse(sResp);
                        if (arr.is_array()) {
                            int bestScore = -1;
                            for (const auto& item : arr) {
                                std::string itemTrack = item.value("trackName", "");
                                double itemDur = (item.contains("duration") && item["duration"].is_number())
                                    ? item["duration"].get<double>() : 0.0;
                                std::string itemLrc = (item.contains("syncedLyrics") && item["syncedLyrics"].is_string())
                                    ? item["syncedLyrics"].get<std::string>() : "";
                                if (itemDur <= 15.0 && itemLrc.empty()) continue;

                                int score = 0;
                                if (!itemLrc.empty()) score += 10;
                                if (itemDur > 15.0) score += 5;
                                if (itemTrack == targetTitleUtf8) score += 20;
                                if (itemTrack.find("Live") == std::string::npos &&
                                    itemTrack.find("Remix") == std::string::npos &&
                                    itemTrack.find("伴奏") == std::string::npos) {
                                    score += 8;
                                }
                                if (score > bestScore) {
                                    bestScore = score;
                                    if (syncedLrc.empty() && !itemLrc.empty()) syncedLrc = itemLrc;
                                    if (fetchedDurationSec <= 15.0 && itemDur > 15.0) fetchedDurationSec = itemDur;
                                }
                            }
                        }
                    } catch (...) {
                    }
                }
            }

            if (!syncedLrc.empty()) {
                std::ofstream ofs(std::filesystem::path(cacheFile), std::ios::binary | std::ios::trunc);
                if (ofs.is_open()) {
                    ofs.write(syncedLrc.data(), static_cast<std::streamsize>(syncedLrc.size()));
                }
                if (!transLrc.empty()) {
                    std::ofstream tfs(std::filesystem::path(transCacheFile), std::ios::binary | std::ios::trunc);
                    if (tfs.is_open()) {
                        tfs.write(transLrc.data(), static_cast<std::streamsize>(transLrc.size()));
                    }
                }
                TrimLyricsCacheIfNeeded(200);
            }
        }

        if (!bridge->alive.load(std::memory_order_acquire) ||
            bridge->activeLyricGen.load(std::memory_order_acquire) != myGen) {
            return;
        }

        auto parsed = syncedLrc.empty() ? std::vector<LyricLine>{} : ParseLrc(syncedLrc);
        if (!parsed.empty() && !transLrc.empty()) {
            MergeTranslationLrc(parsed, transLrc);
        }
        if (fetchedDurationSec <= 15.0 && !parsed.empty()) {
            fetchedDurationSec = parsed.back().timeSec + 12.0;
        }
        {
            std::lock_guard<std::mutex> lock(bridge->mtx);
            bridge->lyricsTrackKey = trackKey;
            bridge->lyrics = std::move(parsed);
            bridge->lyricsDurationSec = fetchedDurationSec;
            bridge->lyricsDirty = true;
        }
        if (bridge->notifyHwnd) {
            PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 0, 0);
        }
    });
}

void MediaService::OnHostMessage() {
    if (!m_bridge) {
        return;
    }

    bool reattach = false;
    bool mediaQueryNeeded = false;
    wmc::GlobalSystemMediaTransportControlsSessionManager pendingMgr{ nullptr };
    bool hasPendingMgr = false;
    bool coverDirty = false;
    bool timelineDirty = false;
    bool lyricsDirty = false;
    bool cdpProgressDirty = false;
    double cdpPosSec = 0.0;
    double cdpDurSec = 0.0;
    bool cdpHasPlaying = false;
    bool cdpIsPlaying = false;
    bool trackChanged = false;
    std::vector<uint8_t> coverBgra;
    UINT coverW = 0;
    UINT coverH = 0;
    D2D1_COLOR_F coverAccent = D2D1::ColorF(0.45f, 0.72f, 1.0f, 1.0f);
    bool coverHasAccent = false;
    std::wstring lyricsKey;
    std::vector<LyricLine> newLyrics;
    double lyricsDurationSec = 0.0;

    {
        std::lock_guard<std::mutex> lock(m_bridge->mtx);
        if (m_bridge->hasPendingSessionManager) {
            pendingMgr = m_bridge->pendingSessionManager;
            m_bridge->pendingSessionManager = nullptr;
            m_bridge->hasPendingSessionManager = false;
            hasPendingMgr = true;
        }
        mediaQueryNeeded = m_bridge->mediaQueryNeeded;
        m_bridge->mediaQueryNeeded = false;
        reattach = m_bridge->sessionReattachNeeded;
        m_bridge->sessionReattachNeeded = false;

        if (!reattach) {
            if (m_bridge->hasSession) {
                m_state.hasSession = true;
            }
            if (m_bridge->playbackDirty) {
                const bool reportedPlaying = m_bridge->isPlaying;
                m_bridge->playbackDirty = false;
                const uint64_t nowMs = GetTickCount64();
                const bool withinGrace = (nowMs - m_lastUserToggleMs) < 1200;
                const bool smtcFlipped = (!m_hasLastSmtcPlaying || reportedPlaying != m_lastSmtcPlaying);
                if (smtcFlipped || !withinGrace) {
                    if (reportedPlaying != m_state.isPlaying) {
                        // 关键修复：暂停时精确冻结当前秒数，恢复播放时重置 QPC 锚点，杜绝暂停后歌词漂移
                        if (!reportedPlaying && m_state.hasTimeline) {
                            m_state.anchorPosSec = CurrentPositionSec();
                        }
                        m_state.isPlaying = reportedPlaying;
                        if (reportedPlaying) {
                            LARGE_INTEGER nowQ{};
                            QueryPerformanceCounter(&nowQ);
                            m_state.anchorQpc = nowQ.QuadPart;
                        }
                    }
                    m_lastSmtcPlaying = reportedPlaying;
                    m_hasLastSmtcPlaying = true;
                }
            }
            if (!m_bridge->title.empty() &&
                (m_bridge->title != m_state.title || m_bridge->artist != m_state.artist)) {
                m_state.title = m_bridge->title;
                m_state.artist = m_bridge->artist;
                trackChanged = true;
            }
            coverDirty = m_bridge->coverDirty;
            if (coverDirty) {
                coverBgra = std::move(m_bridge->coverBgra);
                coverW = m_bridge->coverW;
                coverH = m_bridge->coverH;
                coverAccent = m_bridge->coverAccent;
                coverHasAccent = m_bridge->coverHasAccent;
                m_bridge->coverDirty = false;
            }
            timelineDirty = m_bridge->timelineDirty;
            m_bridge->timelineDirty = false;

            cdpProgressDirty = m_bridge->cdpProgressDirty;
            if (cdpProgressDirty) {
                cdpPosSec = m_bridge->cdpPosSec;
                cdpDurSec = m_bridge->cdpDurSec;
                cdpHasPlaying = m_bridge->cdpHasPlaying;
                cdpIsPlaying = m_bridge->cdpIsPlaying;
                m_bridge->cdpProgressDirty = false;
            }

            lyricsDirty = m_bridge->lyricsDirty;
            if (lyricsDirty) {
                lyricsKey = std::move(m_bridge->lyricsTrackKey);
                newLyrics = std::move(m_bridge->lyrics);
                lyricsDurationSec = m_bridge->lyricsDurationSec;
                m_bridge->lyricsDirty = false;
            }
        }
    }

    if (hasPendingMgr && pendingMgr) {
        auto bridge = m_bridge;
        m_sessionManager = pendingMgr;
        try {
            m_sessionChangedRevoker = m_sessionManager.CurrentSessionChanged(
                winrt::auto_revoke,
                [bridge](auto const&, auto const&) {
                    if (!bridge->alive.load(std::memory_order_acquire)) return;
                    {
                        std::lock_guard<std::mutex> lock(bridge->mtx);
                        bridge->sessionReattachNeeded = true;
                    }
                    if (bridge->notifyHwnd) PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 1, 0);
                });
            m_sessionsChangedRevoker = m_sessionManager.SessionsChanged(
                winrt::auto_revoke,
                [bridge](auto const&, auto const&) {
                    if (!bridge->alive.load(std::memory_order_acquire)) return;
                    {
                        std::lock_guard<std::mutex> lock(bridge->mtx);
                        bridge->sessionReattachNeeded = true;
                    }
                    if (bridge->notifyHwnd) PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 1, 0);
                });
        } catch (...) {
        }
        AttachCurrentSession();
        return;
    }

    if (reattach) {
        AttachCurrentSession();
        return;
    }

    if (mediaQueryNeeded) {
        QuerySessionMediaAsync();
    }

    if (timelineDirty) {
        RefreshTimelineFromSession();
    }
    if (cdpProgressDirty && m_currentSession) {
        std::wstring curApp = ToLowerWide(m_currentSession.SourceAppUserModelId().c_str());
        if (curApp.find(L"cloudmusic") != std::wstring::npos) {
            if (cdpDurSec > 1.0) {
                m_state.durationSec = cdpDurSec;
            }
            if (m_state.durationSec > 1.0) {
                // 若 CDP 秒数真实向前推进，即使 Windows SMTC 漏报/延迟 Playing 事件，也立刻恢复播放态！
                const bool cdpAdvancing = (m_lastCdpPosSec >= 0.0) &&
                                          (cdpPosSec > m_lastCdpPosSec + 0.025) &&
                                          (cdpPosSec < m_lastCdpPosSec + 2.5);
                m_lastCdpPosSec = cdpPosSec;
                if (cdpAdvancing && !m_state.isPlaying && (GetTickCount64() - m_lastUserToggleMs) > 600) {
                    m_state.isPlaying = true;
                    m_lastSmtcPlaying = true;
                    m_hasLastSmtcPlaying = true;
                }
                m_syntheticTimeline = true;
                m_state.hasTimeline = true;
                m_state.anchorPosSec = std::clamp(cdpPosSec, 0.0, m_state.durationSec);
                LARGE_INTEGER nowQ{};
                QueryPerformanceCounter(&nowQ);
                m_state.anchorQpc = nowQ.QuadPart;
            }
        }
    }
    if (coverDirty) {
        m_lastCoverBgra = coverBgra;
        m_lastCoverW = coverW;
        m_lastCoverH = coverH;
        m_lastCoverAccent = coverAccent;
        m_lastCoverHasAccent = coverHasAccent;
        UploadDecodedCover(coverBgra, coverW, coverH, coverAccent, coverHasAccent);
    }
    if (trackChanged && m_state.hasSession) {
        m_lastCdpPosSec = -1.0;
        // 切歌时重置合成时间线锚点（若 SMTC 没报总时长，将在歌词/时长返回后自动点亮进度条）
        if (m_syntheticTimeline || !m_state.hasTimeline) {
            m_syntheticTimeline = false;
            m_state.hasTimeline = false;
            m_state.durationSec = 0.0;
            m_state.anchorPosSec = 0.0;
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            m_state.anchorQpc = now.QuadPart;
        }
        FetchLyricsAsync(m_state.title, m_state.artist);
    }
    if (lyricsDirty && lyricsKey == m_lastLyricTrackKey) {
        m_lyrics = std::move(newLyrics);
        // 兼容网易云音乐等 SMTC 不上报 Timeline 的播放器：用 LRCLIB 真实歌曲总时长合成高精度本地进度条
        if (!m_state.hasTimeline && lyricsDurationSec > 15.0) {
            m_syntheticTimeline = true;
            m_state.hasTimeline = true;
            m_state.durationSec = lyricsDurationSec;
            // 保留从切歌瞬间开始累计的 QPC 锚点，确保播放进度无缝衔接
            if (m_state.anchorQpc == 0) {
                LARGE_INTEGER now{};
                QueryPerformanceCounter(&now);
                m_state.anchorQpc = now.QuadPart;
            }
        }
    }

    NotifyListeners();
}

bool MediaService::DecodeCoverOnWorker(
    const std::vector<uint8_t>& encodedBytes,
    std::vector<uint8_t>& outBgra,
    UINT& outW,
    UINT& outH,
    D2D1_COLOR_F& outAccent,
    bool& outHasAccent)
{
    outBgra.clear();
    outW = 0;
    outH = 0;
    outAccent = D2D1::ColorF(0.45f, 0.72f, 1.0f, 1.0f);
    outHasAccent = false;

    if (encodedBytes.empty()) {
        return false;
    }

    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool didInit = SUCCEEDED(hrInit);
    struct ComGuard {
        bool active;
        ~ComGuard() { if (active) CoUninitialize(); }
    } comGuard{ didInit };

    Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
            return false;
        }
    }

    Microsoft::WRL::ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromMemory(
            const_cast<BYTE*>(encodedBytes.data()),
            static_cast<DWORD>(encodedBytes.size())))) {
        return false;
    }

    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder))) {
        return false;
    }

    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) {
        return false;
    }

    UINT srcW = 0, srcH = 0;
    if (FAILED(frame->GetSize(&srcW, &srcH)) || srcW == 0 || srcH == 0) {
        return false;
    }

    // 统一限制最大 128x128，保持原图比例
    constexpr UINT kMaxCoverPx = 128u;
    UINT dstW = srcW;
    UINT dstH = srcH;
    if (dstW > kMaxCoverPx || dstH > kMaxCoverPx) {
        const double scale = std::min(
            static_cast<double>(kMaxCoverPx) / static_cast<double>(srcW),
            static_cast<double>(kMaxCoverPx) / static_cast<double>(srcH));
        dstW = std::max(1u, static_cast<UINT>(std::lround(srcW * scale)));
        dstH = std::max(1u, static_cast<UINT>(std::lround(srcH * scale)));
    }

    Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
    if (FAILED(wic->CreateBitmapScaler(&scaler)) ||
        FAILED(scaler->Initialize(frame.Get(), dstW, dstH, WICBitmapInterpolationModeFant))) {
        return false;
    }

    Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
    if (FAILED(wic->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(
            scaler.Get(),
            GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeCustom))) {
        return false;
    }

    const UINT stride = dstW * 4u;
    outBgra.resize(static_cast<size_t>(stride) * dstH);
    if (FAILED(converter->CopyPixels(nullptr, stride, static_cast<UINT>(outBgra.size()), outBgra.data()))) {
        outBgra.clear();
        return false;
    }
    outW = dstW;
    outH = dstH;

    // 饱和度加权提取封面主色（用于顶岛极淡内晕光与律动柱着色）
    double sumR = 0.0, sumG = 0.0, sumB = 0.0, sumW = 0.0;
    double fallbackR = 0.0, fallbackG = 0.0, fallbackB = 0.0, fallbackW = 0.0;
    for (UINT y = 0; y < dstH; y += 2) {
        const uint8_t* row = outBgra.data() + static_cast<size_t>(y) * stride;
        for (UINT x = 0; x < dstW; x += 2) {
            const uint8_t a = row[x * 4 + 3];
            if (a < 180) {
                continue;
            }
            const float invA = 255.0f / static_cast<float>(a);
            const float b = std::clamp(static_cast<float>(row[x * 4 + 0]) * invA / 255.0f, 0.0f, 1.0f);
            const float g = std::clamp(static_cast<float>(row[x * 4 + 1]) * invA / 255.0f, 0.0f, 1.0f);
            const float r = std::clamp(static_cast<float>(row[x * 4 + 2]) * invA / 255.0f, 0.0f, 1.0f);
            const float maxC = std::max({ r, g, b });
            const float minC = std::min({ r, g, b });
            const float sat = (maxC > 0.01f) ? ((maxC - minC) / maxC) : 0.0f;
            const float luma = 0.299f * r + 0.587f * g + 0.114f * b;

            fallbackR += r;
            fallbackG += g;
            fallbackB += b;
            fallbackW += 1.0;

            if (luma > 0.12f && luma < 0.92f && sat > 0.18f) {
                const double w = static_cast<double>(sat * sat * (0.4f + 0.6f * luma));
                sumR += r * w;
                sumG += g * w;
                sumB += b * w;
                sumW += w;
            }
        }
    }

    float ar = 0.45f, ag = 0.72f, ab = 1.0f;
    if (sumW > 0.5) {
        ar = static_cast<float>(sumR / sumW);
        ag = static_cast<float>(sumG / sumW);
        ab = static_cast<float>(sumB / sumW);
        outHasAccent = true;
    } else if (fallbackW > 1.0) {
        ar = static_cast<float>(fallbackR / fallbackW);
        ag = static_cast<float>(fallbackG / fallbackW);
        ab = static_cast<float>(fallbackB / fallbackW);
        outHasAccent = true;
    }

    // 适度提亮暗色主色，避免在深色液态玻璃上失去光感
    if (outHasAccent) {
        const float luma = 0.299f * ar + 0.587f * ag + 0.114f * ab;
        if (luma < 0.36f) {
            const float boost = (0.36f - luma) * 0.75f;
            ar = std::clamp(ar + boost, 0.0f, 1.0f);
            ag = std::clamp(ag + boost, 0.0f, 1.0f);
            ab = std::clamp(ab + boost, 0.0f, 1.0f);
        }
        outAccent = D2D1::ColorF(ar, ag, ab, 1.0f);
    }
    return true;
}

void MediaService::UploadDecodedCover(
    const std::vector<uint8_t>& bgraPixels,
    UINT width,
    UINT height,
    D2D1_COLOR_F accent,
    bool hasAccent)
{
    m_coverBitmap.Reset();
    m_state.coverBitmap = nullptr;
    m_state.coverAccent = accent;
    m_state.hasCoverAccent = hasAccent;

    if (bgraPixels.empty() || width == 0 || height == 0 || !m_decodeContext) {
        return;
    }

    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));

    if (SUCCEEDED(m_decodeContext->CreateBitmap(
            D2D1::SizeU(width, height),
            bgraPixels.data(),
            width * 4u,
            &props,
            &m_coverBitmap))) {
        m_state.coverBitmap = m_coverBitmap.Get();
    }
}

int MediaService::SessionCount() const {
    if (!m_sessionManager) {
        return 0;
    }
    try {
        return static_cast<int>(m_sessionManager.GetSessions().Size());
    } catch (...) {
        return 0;
    }
}

std::wstring MediaService::CurrentSourceLabel() const {
    if (!m_currentSession) {
        return {};
    }
    try {
        return FriendlyAppName(m_currentSession.SourceAppUserModelId().c_str());
    } catch (...) {
        return {};
    }
}

void MediaService::CycleNextSession() {
    if (!m_sessionManager) {
        return;
    }
    try {
        auto sessions = m_sessionManager.GetSessions();
        const uint32_t n = sessions.Size();
        if (n <= 1) {
            return;
        }
        std::wstring curAppId = m_currentSession ? std::wstring(m_currentSession.SourceAppUserModelId().c_str()) : L"";
        uint32_t curIdx = 0;
        for (uint32_t i = 0; i < n; ++i) {
            if (auto s = sessions.GetAt(i)) {
                if (std::wstring(s.SourceAppUserModelId().c_str()) == curAppId) {
                    curIdx = i;
                    break;
                }
            }
        }
        auto nextSession = sessions.GetAt((curIdx + 1) % n);
        if (nextSession) {
            m_pinnedAppId = nextSession.SourceAppUserModelId().c_str();
            AttachSession(nextSession);
        }
    } catch (...) {
    }
}

void MediaService::UnlockPinnedSession() {
    m_pinnedAppId.clear();
    AttachCurrentSession();
}

bool MediaService::ActivateCurrentPlayerWindow() {
    if (!m_currentSession) return false;
    std::wstring appId;
    try {
        appId = m_currentSession.SourceAppUserModelId().c_str();
    } catch (...) {
        return false;
    }
    if (appId.empty()) return false;

    struct FindCtx {
        std::wstring appId;
        HWND found = nullptr;
    } ctx{ appId, nullptr };

    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<FindCtx*>(lp);
        if (!IsWindowVisible(hwnd)) return TRUE;
        const std::wstring stem = GetExeStemFromHwnd(hwnd);
        if (!stem.empty() && AppIdMatchesExeStem(c->appId, stem)) {
            c->found = hwnd;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    if (ctx.found && IsWindow(ctx.found)) {
        if (IsIconic(ctx.found)) {
            ShowWindowAsync(ctx.found, SW_RESTORE);
        }
        SetForegroundWindow(ctx.found);
        return true;
    }
    return false;
}

void MediaService::PollSessionState() {
    if (m_sessionManager) {
        try {
            const std::wstring fgStem = GetExeStemFromHwnd(GetForegroundWindow());
            std::wstring curAppId = m_currentSession ? std::wstring(m_currentSession.SourceAppUserModelId().c_str()) : L"";
            auto sessions = m_sessionManager.GetSessions();

            // 尊重用户手动锁定的媒体源：仅在未锁定时自动跟随前台媒体窗口
            if (m_pinnedAppId.empty() && !fgStem.empty() && !AppIdMatchesExeStem(curAppId, fgStem)) {
                for (uint32_t i = 0; i < sessions.Size(); ++i) {
                    auto s = sessions.GetAt(i);
                    if (!s) continue;
                    if (AppIdMatchesExeStem(s.SourceAppUserModelId().c_str(), fgStem)) {
                        AttachSession(s);
                        return;
                    }
                }
            }

            bool curPlaying = false;
            if (m_currentSession) {
                if (auto pi = m_currentSession.GetPlaybackInfo()) {
                    curPlaying = (pi.PlaybackStatus() == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing);
                    if (auto rateRef = pi.PlaybackRate()) {
                        const double r = rateRef.Value();
                        if (std::isfinite(r) && r >= 0.25 && r <= 4.0) {
                            m_playbackRate = r;
                        }
                    }
                }
            }
            if (!curPlaying && m_pinnedAppId.empty()) {
                for (uint32_t i = 0; i < sessions.Size(); ++i) {
                    auto s = sessions.GetAt(i);
                    if (!s) continue;
                    std::wstring appId(s.SourceAppUserModelId().c_str());
                    if (appId == curAppId) continue;
                    if (auto pi = s.GetPlaybackInfo()) {
                        if (pi.PlaybackStatus() == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing) {
                            AttachSession(s);
                            return;
                        }
                    }
                }
            }
        } catch (...) {
        }
    }

    if (!m_currentSession) {
        return;
    }
    bool changed = false;
    try {
        // 1. 仅当 SMTC PlaybackStatus 相对上次真实发生变化时同步（避免被永远回报 Paused 的网页播放器冲掉乐观状态）
        if (auto info = m_currentSession.GetPlaybackInfo()) {
            const bool reportedPlaying =
                info.PlaybackStatus() == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
            if (!m_hasLastSmtcPlaying) {
                m_lastSmtcPlaying = reportedPlaying;
                m_hasLastSmtcPlaying = true;
                if (reportedPlaying != m_state.isPlaying) {
                    m_state.isPlaying = reportedPlaying;
                    changed = true;
                }
            } else if (reportedPlaying != m_lastSmtcPlaying) {
                m_lastSmtcPlaying = reportedPlaying;
                if (reportedPlaying != m_state.isPlaying) {
                    if (!reportedPlaying && m_state.hasTimeline) {
                        m_state.anchorPosSec = CurrentPositionSec();
                    }
                    m_state.isPlaying = reportedPlaying;
                    if (reportedPlaying) {
                        LARGE_INTEGER now{};
                        QueryPerformanceCounter(&now);
                        m_state.anchorQpc = now.QuadPart;
                    }
                    changed = true;
                }
            }
        }

        // 2. 检查 Timeline Position：若状态虽报 Paused 但进度确实在向前推进，则判定为正在播放
        if (auto tl = m_currentSession.GetTimelineProperties()) {
            const int64_t posTicks = tl.Position().count();
            const uint64_t nowMs = GetTickCount64();
            if (m_lastSmtcPosTicks >= 0 && (nowMs - m_lastUserToggleMs) > 1200) {
                if (posTicks > m_lastSmtcPosTicks + 500000) { // 前进超过 50ms
                    if (!m_state.isPlaying) {
                        m_state.isPlaying = true;
                        LARGE_INTEGER now{};
                        QueryPerformanceCounter(&now);
                        m_state.anchorQpc = now.QuadPart;
                        changed = true;
                    }
                }
            }
            m_lastSmtcPosTicks = posTicks;
        }

        const bool hadTimeline = m_state.hasTimeline;
        const double oldDur = m_state.durationSec;
        RefreshTimelineFromSession();
        if (m_state.hasTimeline != hadTimeline || std::abs(m_state.durationSec - oldDur) > 0.5) {
            changed = true;
        }
    } catch (...) {
    }
    if (changed) {
        NotifyListeners();
    }
}

void MediaService::TrySkipPrevious() {
    if (!m_currentSession) {
        return;
    }
    auto bridge = m_bridge;
    auto session = m_currentSession;
    try {
        auto op = session.TrySkipPreviousAsync();
        op.Completed([this, bridge](auto const&, winrt::Windows::Foundation::AsyncStatus) {
            if (!bridge || !bridge->alive.load(std::memory_order_acquire)) {
                return;
            }
            {
                std::lock_guard<std::mutex> lock(bridge->mtx);
                bridge->timelineDirty = true;
            }
            if (bridge->notifyHwnd) {
                PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 0, 0);
            }
        });
    } catch (...) {
    }
}

void MediaService::TryTogglePlayPause() {
    if (!m_currentSession) {
        return;
    }

    // 1. 立即乐观切换播放/暂停态与时间线锚点，记录点击时间戳防止旧 SMTC 状态回冲
    const bool nextPlaying = !m_state.isPlaying;
    if (!nextPlaying && m_state.hasTimeline) {
        m_state.anchorPosSec = CurrentPositionSec();
    }
    m_state.isPlaying = nextPlaying;
    m_lastUserToggleMs = GetTickCount64();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    m_state.anchorQpc = now.QuadPart;
    NotifyListeners();

    // 2. 始终调用 TryTogglePlayPauseAsync（对 MSEdge/Chrome 抖音等 Status 卡在 Paused 的网页也能正常切换播放与暂停）
    auto bridge = m_bridge;
    auto session = m_currentSession;
    try {
        auto op = session.TryTogglePlayPauseAsync();
        op.Completed([bridge, session](auto const&, winrt::Windows::Foundation::AsyncStatus) {
            if (!bridge || !bridge->alive.load(std::memory_order_acquire)) {
                return;
            }
            WorkerPool::Instance().Post([bridge, session]() {
                Sleep(450);
                if (!bridge->alive.load(std::memory_order_acquire)) {
                    return;
                }
                try {
                    if (auto pi = session.GetPlaybackInfo()) {
                        const bool realPlaying =
                            pi.PlaybackStatus() == wmc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                        std::lock_guard<std::mutex> lock(bridge->mtx);
                        bridge->hasSession = true;
                        bridge->isPlaying = realPlaying;
                        bridge->playbackDirty = true;
                        bridge->timelineDirty = true;
                    }
                    if (bridge->notifyHwnd && bridge->alive.load(std::memory_order_acquire)) {
                        PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 0, 0);
                    }
                } catch (...) {
                }
            });
        });
    } catch (...) {
    }
}

void MediaService::TrySkipNext() {
    if (!m_currentSession) {
        return;
    }
    auto bridge = m_bridge;
    auto session = m_currentSession;
    try {
        auto op = session.TrySkipNextAsync();
        op.Completed([bridge](auto const&, winrt::Windows::Foundation::AsyncStatus) {
            if (!bridge || !bridge->alive.load(std::memory_order_acquire)) {
                return;
            }
            {
                std::lock_guard<std::mutex> lock(bridge->mtx);
                bridge->timelineDirty = true;
            }
            if (bridge->notifyHwnd) {
                PostMessageW(bridge->notifyHwnd, kMsgMediaServiceUpdate, 0, 0);
            }
        });
    } catch (...) {
    }
}

void MediaService::SeekToSeconds(double sec) {
    if (!m_state.hasTimeline || m_state.durationSec <= 0.0) {
        return;
    }
    double clamped = std::clamp(sec, 0.0, m_state.durationSec);

    // 立即更新本地锚点（真实 SMTC 与网易云合成时间线均零延迟同步进度条与全屏桌面歌词）
    m_state.anchorPosSec = clamped;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    m_state.anchorQpc = now.QuadPart;

    if (m_currentSession && !m_syntheticTimeline) {
        int64_t targetTicks = m_state.startTimeTicks + static_cast<int64_t>(clamped * 10000000.0);
        try {
            m_currentSession.TryChangePlaybackPositionAsync(targetTicks);
        } catch (...) {
        }
    }
    NotifyListeners();
}

} // namespace lg
