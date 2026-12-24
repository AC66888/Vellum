#pragma once

#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/ConfigManager.h"

namespace lg {

class SecretStore;

struct QuotaStatus {
    std::wstring accountId;
    std::wstring name;
    std::wstring unit = L"$";
    std::wstring maskedKey;
    std::wstring detailText;
    int mode = 0;
    int subCycleHours = 5;
    double used = 0.0;
    double limit = 0.0;
    double remaining = 0.0;
    float remainRatio = 1.0f; // 0.0 ~ 1.0
    std::wstring resetText;
    std::wstring updatedTimeText;
    std::wstring errorText;
    bool ok = false;
};

class QuotaService {
public:
    static constexpr UINT kMsgQuotaUpdated = WM_APP + 160;

    QuotaService() = default;
    ~QuotaService();

    QuotaService(const QuotaService&) = delete;
    QuotaService& operator=(const QuotaService&) = delete;

    void Initialize(HWND hostHwnd, const ConfigManager& config, const SecretStore& secrets);
    void ReloadConfig();
    void Shutdown();

    void RefreshNow();
    void RefreshIfStale(int cooldownSec = 60);
    static QuotaStatus TestAccount(const AiAccountConfig& acc, const std::wstring& secret);
    static std::wstring MaskSecret(const std::wstring& secret);
    void OnHostMessage();

    void AddListener(void* token, std::function<void()> cb);
    void RemoveListener(void* token);

    std::vector<QuotaStatus> Snapshots() const;

private:
    void StopWorkers();
    void StartWorkersIfNeeded();
    void HttpWorkerLoop();
    void LocalBridgeWatcherLoop();
    void FetchAllHttpAccounts();
    void ReadAllLocalBridgeAccounts();

    static QuotaStatus QuerySingleHttpAccount(const AiAccountConfig& acc, const std::wstring& secret);
    static QuotaStatus EvaluateSubscriptionAccount(const AiAccountConfig& acc);
    static QuotaStatus ReadLocalJsonAccount(const AiAccountConfig& acc);
    static std::wstring CurrentHHMM();

    ULONGLONG m_lastRefreshMs = 0;

    HWND m_hostHwnd = nullptr;
    const ConfigManager* m_config = nullptr;
    const SecretStore* m_secrets = nullptr;

    mutable std::mutex m_dataMtx;
    std::vector<QuotaStatus> m_statuses;

    std::atomic<bool> m_stop{ false };
    std::atomic<bool> m_manualTrigger{ false };
    std::mutex m_cvMtx;
    std::condition_variable m_cv;
    std::thread m_httpThread;

    HANDLE m_bridgeStopEvent = nullptr;
    std::thread m_bridgeThread;

    std::vector<std::pair<void*, std::function<void()>>> m_listeners;
};

} // namespace lg
