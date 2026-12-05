#include "core/QuotaService.h"
#include "core/SecretStore.h"

#include <winhttp.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace lg {

using json = nlohmann::json;

namespace {

bool ParseUrlComponents(const std::wstring& url, std::wstring& host, INTERNET_PORT& port, std::wstring& path, bool& isHttps) {
    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostBuf[256]{};
    wchar_t pathBuf[1024]{};
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = ARRAYSIZE(hostBuf);
    uc.lpszUrlPath = pathBuf;
    uc.dwUrlPathLength = ARRAYSIZE(pathBuf);
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc)) {
        return false;
    }
    host.assign(uc.lpszHostName, uc.dwHostNameLength);
    path.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (path.empty()) {
        path = L"/";
    }
    port = uc.nPort;
    isHttps = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    return !host.empty();
}

bool HttpGetJson(const std::wstring& url, const std::wstring& headerName, const std::wstring& secret, std::string& outBody, std::wstring& outErr) {
    std::wstring host, path;
    INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
    bool isHttps = true;
    if (!ParseUrlComponents(url, host, port, path, isHttps)) {
        outErr = L"URL 格式无效";
        return false;
    }

    HINTERNET hSession = WinHttpOpen(L"LiquidGlass/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
    if (!hSession) {
        outErr = L"WinHTTP 初始化失败";
        return false;
    }
    WinHttpSetTimeouts(hSession, 5000, 5000, 5000, 5000);

    bool ok = false;
    HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), port, 0);
    if (hConnect) {
        DWORD flags = isHttps ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hReq = WinHttpOpenRequest(hConnect, L"GET", path.c_str(), nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (hReq) {
            std::wstring headers = L"Accept: application/json\r\n";
            if (!secret.empty()) {
                std::wstring hName = headerName.empty() ? L"Authorization" : headerName;
                if (_wcsicmp(hName.c_str(), L"Authorization") == 0 && secret.find(L' ') == std::wstring::npos) {
                    headers += hName + L": Bearer " + secret + L"\r\n";
                } else {
                    headers += hName + L": " + secret + L"\r\n";
                }
            }

            if (WinHttpSendRequest(hReq, headers.c_str(), static_cast<DWORD>(headers.size()),
                                   WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(hReq, nullptr)) {
                DWORD status = 0;
                DWORD stLen = sizeof(status);
                WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &status, &stLen, WINHTTP_NO_HEADER_INDEX);
                DWORD avail = 0;
                while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0 && outBody.size() < 262144) {
                    size_t old = outBody.size();
                    outBody.resize(old + avail);
                    DWORD read = 0;
                    if (!WinHttpReadData(hReq, outBody.data() + old, avail, &read) || read == 0) {
                        outBody.resize(old);
                        break;
                    }
                    outBody.resize(old + read);
                }
                if (status >= 200 && status < 300) {
                    ok = true;
                } else {
                    wchar_t eb[32]{};
                    swprintf_s(eb, L"HTTP %lu", status);
                    outErr = eb;
                }
            } else {
                outErr = L"网络请求失败";
            }
            WinHttpCloseHandle(hReq);
        }
        WinHttpCloseHandle(hConnect);
    }
    WinHttpCloseHandle(hSession);
    return ok;
}

// 轻量点分 JSONPath 提取（支持 a.b.c 与数组下标 a[0].b）
const json* ResolveJsonPath(const json& root, const std::wstring& pathW) {
    if (pathW.empty()) {
        return nullptr;
    }
    std::string path = ConfigManager::WideToUtf8(pathW);
    if (!path.empty() && path[0] == '$') {
        path = path.substr(1);
        if (!path.empty() && path[0] == '.') {
            path = path.substr(1);
        }
    }

    const json* cur = &root;
    size_t start = 0;
    while (start < path.size() && cur) {
        size_t dot = path.find('.', start);
        std::string token = (dot == std::string::npos) ? path.substr(start) : path.substr(start, dot - start);
        start = (dot == std::string::npos) ? path.size() : (dot + 1);
        if (token.empty()) {
            continue;
        }

        size_t br = token.find('[');
        if (br != std::string::npos) {
            std::string key = token.substr(0, br);
            if (!key.empty()) {
                if (!cur->is_object() || !cur->contains(key)) {
                    return nullptr;
                }
                cur = &(*cur)[key];
            }
            size_t endBr = token.find(']', br);
            if (endBr == std::string::npos || !cur->is_array()) {
                return nullptr;
            }
            size_t idx = static_cast<size_t>(std::strtoul(token.substr(br + 1, endBr - br - 1).c_str(), nullptr, 10));
            if (idx >= cur->size()) {
                return nullptr;
            }
            cur = &(*cur)[idx];
        } else {
            if (!cur->is_object() || !cur->contains(token)) {
                return nullptr;
            }
            cur = &(*cur)[token];
        }
    }
    return cur;
}

bool ExtractNumber(const json& root, const std::wstring& pathW, double& outVal) {
    const json* node = ResolveJsonPath(root, pathW);
    if (!node) {
        return false;
    }
    if (node->is_number()) {
        outVal = node->get<double>();
        return true;
    }
    if (node->is_string()) {
        try {
            outVal = std::stod(node->get<std::string>());
            return true;
        } catch (...) {
        }
    }
    return false;
}

std::wstring ExtractString(const json& root, const std::wstring& pathW) {
    const json* node = ResolveJsonPath(root, pathW);
    if (!node) {
        return {};
    }
    if (node->is_string()) {
        return ConfigManager::Utf8ToWide(node->get<std::string>());
    }
    if (node->is_number()) {
        return ConfigManager::Utf8ToWide(node->dump());
    }
    return {};
}

} // namespace

QuotaService::~QuotaService() {
    Shutdown();
}

void QuotaService::Initialize(HWND hostHwnd, const ConfigManager& config, const SecretStore& secrets) {
    Shutdown();
    m_hostHwnd = hostHwnd;
    m_config = &config;
    m_secrets = &secrets;
    ReloadConfig();
}

void QuotaService::Shutdown() {
    StopWorkers();
    m_listeners.clear();
    m_hostHwnd = nullptr;
    m_config = nullptr;
    m_secrets = nullptr;
}

void QuotaService::StopWorkers() {
    m_stop.store(true, std::memory_order_release);
    m_cv.notify_all();
    if (m_httpThread.joinable()) {
        m_httpThread.join();
    }
    if (m_bridgeStopEvent) {
        SetEvent(m_bridgeStopEvent);
    }
    if (m_bridgeThread.joinable()) {
        m_bridgeThread.join();
    }
    if (m_bridgeStopEvent) {
        CloseHandle(m_bridgeStopEvent);
        m_bridgeStopEvent = nullptr;
    }
}

void QuotaService::ReloadConfig() {
    StopWorkers();
    {
        std::lock_guard<std::mutex> lock(m_dataMtx);
        m_statuses.clear();
        if (m_config) {
            for (const auto& acc : m_config->Config().aiAccounts) {
                QuotaStatus st;
                st.accountId = acc.id;
                st.name = acc.name;
                st.unit = acc.unit;
                st.errorText = L"等待刷新...";
                m_statuses.push_back(std::move(st));
            }
        }
    }
    StartWorkersIfNeeded();
    if (m_hostHwnd) {
        PostMessageW(m_hostHwnd, kMsgQuotaUpdated, 0, 0);
    }
}

void QuotaService::StartWorkersIfNeeded() {
    if (!m_config || m_config->Config().aiAccounts.empty()) {
        // 未配置任何 AI 账号时，绝不启动后台线程（0 内存、0 网络开销）
        return;
    }

    bool hasHttp = false;
    bool hasLocal = false;
    for (const auto& acc : m_config->Config().aiAccounts) {
        if (acc.mode == 2) {
            hasLocal = true;
        } else {
            hasHttp = true;
        }
    }

    m_stop.store(false, std::memory_order_release);
    if (hasHttp) {
        m_httpThread = std::thread(&QuotaService::HttpWorkerLoop, this);
    }
    if (hasLocal) {
        m_bridgeStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (m_bridgeStopEvent) {
            m_bridgeThread = std::thread(&QuotaService::LocalBridgeWatcherLoop, this);
        }
    }
}

void QuotaService::RefreshNow() {
    if (!m_config || m_config->Config().aiAccounts.empty()) {
        return;
    }
    ReadAllLocalBridgeAccounts();
    m_manualTrigger.store(true, std::memory_order_release);
    m_cv.notify_one();
}

void QuotaService::AddListener(void* token, std::function<void()> cb) {
    RemoveListener(token);
    m_listeners.emplace_back(token, std::move(cb));
}

void QuotaService::RemoveListener(void* token) {
    m_listeners.erase(
        std::remove_if(m_listeners.begin(), m_listeners.end(), [token](const auto& p) { return p.first == token; }),
        m_listeners.end());
}

void QuotaService::OnHostMessage() {
    auto copy = m_listeners;
    for (const auto& [tok, cb] : copy) {
        if (cb) {
            cb();
        }
    }
}

std::vector<QuotaStatus> QuotaService::Snapshots() const {
    std::lock_guard<std::mutex> lock(m_dataMtx);
    return m_statuses;
}

std::wstring QuotaService::CurrentHHMM() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[16]{};
    swprintf_s(buf, L"%02u:%02u", st.wHour, st.wMinute);
    return buf;
}

QuotaStatus QuotaService::QuerySingleHttpAccount(const AiAccountConfig& acc, const std::wstring& secret) {
    QuotaStatus st;
    st.accountId = acc.id;
    st.name = acc.name;
    st.unit = acc.unit;
    st.updatedTimeText = CurrentHHMM();

    std::string body;
    std::wstring err;

    if (acc.mode == 0) {
        // 模式 1：标准 OpenAI 兼容 Billing / Credit Grants 接口
        std::wstring base = acc.endpointUrl;
        while (!base.empty() && base.back() == L'/') {
            base.pop_back();
        }
        std::wstring subUrl = base + L"/v1/dashboard/billing/subscription";
        std::wstring grantUrl = base + L"/dashboard/billing/credit_grants";

        if (HttpGetJson(grantUrl, L"Authorization", secret, body, err)) {
            try {
                auto j = json::parse(body);
                st.limit = j.value("total_granted", 0.0);
                st.used = j.value("total_used", 0.0);
                st.remaining = j.value("total_available", std::max(0.0, st.limit - st.used));
                st.remainRatio = (st.limit > 0.0) ? std::clamp(static_cast<float>(st.remaining / st.limit), 0.0f, 1.0f) : 0.0f;
                st.ok = true;
                return st;
            } catch (...) {
            }
        }

        body.clear();
        err.clear();
        if (HttpGetJson(subUrl, L"Authorization", secret, body, err)) {
            try {
                auto j = json::parse(body);
                st.limit = j.value("hard_limit_usd", j.value("system_hard_limit_usd", 0.0));
                st.used = j.value("used_usd", 0.0);
                st.remaining = std::max(0.0, st.limit - st.used);
                st.remainRatio = (st.limit > 0.0) ? std::clamp(static_cast<float>(st.remaining / st.limit), 0.0f, 1.0f) : 0.0f;
                st.ok = true;
                return st;
            } catch (...) {
                err = L"JSON 解析失败";
            }
        }
        st.errorText = err.empty() ? L"查询失败" : err;
        return st;
    }

    // 模式 2：通用自定义 HTTP + JSONPath（适配各类中转站、DSH、Muse 等）
    if (!HttpGetJson(acc.endpointUrl, acc.authHeader, secret, body, err)) {
        st.errorText = err.empty() ? L"请求失败" : err;
        return st;
    }

    try {
        auto j = json::parse(body);
        bool hasUsed = ExtractNumber(j, acc.usedPath, st.used);
        bool hasLimit = ExtractNumber(j, acc.limitPath, st.limit);
        bool hasRemain = ExtractNumber(j, acc.remainPath, st.remaining);
        st.resetText = ExtractString(j, acc.resetPath);

        if (!hasRemain && hasLimit && hasUsed) {
            st.remaining = std::max(0.0, st.limit - st.used);
            hasRemain = true;
        } else if (!hasUsed && hasLimit && hasRemain) {
            st.used = std::max(0.0, st.limit - st.remaining);
        } else if (!hasLimit && hasUsed && hasRemain) {
            st.limit = st.used + st.remaining;
            hasLimit = true;
        }

        if (hasLimit && st.limit > 0.0) {
            st.remainRatio = std::clamp(static_cast<float>(st.remaining / st.limit), 0.0f, 1.0f);
        } else if (hasRemain && acc.unit == L"%") {
            st.remainRatio = std::clamp(static_cast<float>(st.remaining / 100.0), 0.0f, 1.0f);
        } else {
            st.remainRatio = hasRemain ? 1.0f : 0.0f;
        }
        st.ok = (hasUsed || hasLimit || hasRemain);
        if (!st.ok) {
            st.errorText = L"未匹配到额度字段";
        }
    } catch (...) {
        st.errorText = L"返回非 JSON 格式";
    }
    return st;
}

QuotaStatus QuotaService::ReadLocalJsonAccount(const AiAccountConfig& acc) {
    QuotaStatus st;
    st.accountId = acc.id;
    st.name = acc.name;
    st.unit = acc.unit;
    st.updatedTimeText = CurrentHHMM();

    std::ifstream ifs(std::filesystem::path(acc.endpointUrl), std::ios::binary);
    if (!ifs.is_open()) {
        st.errorText = L"未找到本地状态文件";
        return st;
    }

    try {
        auto j = json::parse(ifs);
        bool hasUsed = ExtractNumber(j, acc.usedPath.empty() ? L"used" : acc.usedPath, st.used);
        bool hasLimit = ExtractNumber(j, acc.limitPath.empty() ? L"limit" : acc.limitPath, st.limit);
        bool hasRemain = ExtractNumber(j, acc.remainPath.empty() ? L"remaining" : acc.remainPath, st.remaining);
        st.resetText = ExtractString(j, acc.resetPath.empty() ? L"reset_at" : acc.resetPath);

        if (!hasRemain && hasLimit && hasUsed) {
            st.remaining = std::max(0.0, st.limit - st.used);
            hasRemain = true;
        } else if (!hasLimit && hasUsed && hasRemain) {
            st.limit = st.used + st.remaining;
            hasLimit = true;
        }
        st.remainRatio = (hasLimit && st.limit > 0.0)
            ? std::clamp(static_cast<float>(st.remaining / st.limit), 0.0f, 1.0f)
            : (hasRemain && acc.unit == L"%" ? std::clamp(static_cast<float>(st.remaining / 100.0), 0.0f, 1.0f) : 0.0f);
        st.ok = (hasUsed || hasLimit || hasRemain);
        if (!st.ok) {
            st.errorText = L"字段为空";
        }
    } catch (...) {
        st.errorText = L"JSON 解析错误";
    }
    return st;
}

void QuotaService::FetchAllHttpAccounts() {
    if (!m_config || !m_secrets) {
        return;
    }
    auto accounts = m_config->Config().aiAccounts;
    bool updatedAny = false;

    for (const auto& acc : accounts) {
        if (m_stop.load(std::memory_order_acquire)) {
            return;
        }
        if (acc.mode == 2) {
            continue;
        }
        std::wstring secret = m_secrets->GetSecret(acc.id);
        QuotaStatus res = QuerySingleHttpAccount(acc, secret);
        {
            std::lock_guard<std::mutex> lock(m_dataMtx);
            for (auto& s : m_statuses) {
                if (s.accountId == acc.id) {
                    s = std::move(res);
                    updatedAny = true;
                    break;
                }
            }
        }
    }

    if (updatedAny && m_hostHwnd && !m_stop.load(std::memory_order_acquire)) {
        PostMessageW(m_hostHwnd, kMsgQuotaUpdated, 0, 0);
    }
}

void QuotaService::ReadAllLocalBridgeAccounts() {
    if (!m_config) {
        return;
    }
    auto accounts = m_config->Config().aiAccounts;
    bool updatedAny = false;

    for (const auto& acc : accounts) {
        if (acc.mode != 2) {
            continue;
        }
        QuotaStatus res = ReadLocalJsonAccount(acc);
        {
            std::lock_guard<std::mutex> lock(m_dataMtx);
            for (auto& s : m_statuses) {
                if (s.accountId == acc.id) {
                    s = std::move(res);
                    updatedAny = true;
                    break;
                }
            }
        }
    }

    if (updatedAny && m_hostHwnd && !m_stop.load(std::memory_order_acquire)) {
        PostMessageW(m_hostHwnd, kMsgQuotaUpdated, 0, 0);
    }
}

void QuotaService::HttpWorkerLoop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    while (!m_stop.load(std::memory_order_acquire)) {
        FetchAllHttpAccounts();
        if (m_stop.load(std::memory_order_acquire)) {
            break;
        }

        int mins = m_config ? std::clamp(m_config->Config().aiRefreshMinutes, 1, 120) : 5;
        std::unique_lock<std::mutex> lock(m_cvMtx);
        m_cv.wait_for(lock, std::chrono::minutes(mins), [this]() {
            return m_stop.load(std::memory_order_acquire) ||
                   m_manualTrigger.exchange(false, std::memory_order_acq_rel);
        });
    }
}

void QuotaService::LocalBridgeWatcherLoop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    ReadAllLocalBridgeAccounts();

    if (!m_config) {
        return;
    }

    std::vector<std::wstring> dirs;
    for (const auto& acc : m_config->Config().aiAccounts) {
        if (acc.mode == 2 && !acc.endpointUrl.empty()) {
            std::wstring dir = std::filesystem::path(acc.endpointUrl).parent_path().wstring();
            if (!dir.empty() && std::find(dirs.begin(), dirs.end(), dir) == dirs.end()) {
                dirs.push_back(std::move(dir));
            }
        }
    }
    if (dirs.empty()) {
        return;
    }

    struct WatchDir {
        HANDLE hDir = INVALID_HANDLE_VALUE;
        HANDLE hEv = nullptr;
        OVERLAPPED ov{};
        std::vector<BYTE> buf;
    };

    std::vector<WatchDir> watchers;
    for (const auto& d : dirs) {
        HANDLE hDir = CreateFileW(
            d.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
        if (hDir == INVALID_HANDLE_VALUE) {
            continue;
        }
        HANDLE hEv = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!hEv) {
            CloseHandle(hDir);
            continue;
        }
        WatchDir w;
        w.hDir = hDir;
        w.hEv = hEv;
        w.ov.hEvent = hEv;
        w.buf.resize(2048);
        watchers.push_back(std::move(w));
    }

    if (watchers.empty()) {
        return;
    }

    auto arm = [](WatchDir& w) {
        ResetEvent(w.hEv);
        w.ov = {};
        w.ov.hEvent = w.hEv;
        ReadDirectoryChangesW(w.hDir, w.buf.data(), static_cast<DWORD>(w.buf.size()), FALSE,
                              FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_FILE_NAME,
                              nullptr, &w.ov, nullptr);
    };

    std::vector<HANDLE> handles;
    handles.push_back(m_bridgeStopEvent);
    for (auto& w : watchers) {
        arm(w);
        handles.push_back(w.hEv);
    }

    while (!m_stop.load(std::memory_order_acquire)) {
        DWORD res = WaitForMultipleObjects(static_cast<DWORD>(handles.size()), handles.data(), FALSE, INFINITE);
        if (res == WAIT_OBJECT_0 || m_stop.load(std::memory_order_acquire)) {
            break;
        }
        if (res > WAIT_OBJECT_0 && res < WAIT_OBJECT_0 + handles.size()) {
            size_t idx = static_cast<size_t>(res - WAIT_OBJECT_0 - 1);
            DWORD bytes = 0;
            GetOverlappedResult(watchers[idx].hDir, &watchers[idx].ov, &bytes, FALSE);
            arm(watchers[idx]);
            if (WaitForSingleObject(m_bridgeStopEvent, 200) == WAIT_OBJECT_0) {
                break;
            }
            ReadAllLocalBridgeAccounts();
        }
    }

    for (auto& w : watchers) {
        CancelIo(w.hDir);
        CloseHandle(w.hEv);
        CloseHandle(w.hDir);
    }
}

} // namespace lg
