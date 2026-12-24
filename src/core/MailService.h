#pragma once

#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/ConfigManager.h"

namespace lg {

class SecretStore;

struct MailHeaderItem {
    std::wstring accountId;
    std::wstring accountLabel;
    std::wstring webmailUrl;
    std::wstring uid;
    std::wstring from;
    std::wstring subject;
    std::wstring dateText;
    std::wstring snippet;
    bool isUnread = true;
};

class MailService {
public:
    static constexpr UINT kMsgMailUpdated = WM_APP + 161;

    MailService() = default;
    ~MailService();

    MailService(const MailService&) = delete;
    MailService& operator=(const MailService&) = delete;

    void Initialize(HWND hostHwnd, const ConfigManager& config, const SecretStore& secrets);
    void ReloadConfig();
    void Shutdown();

    void RefreshNow();
    void MarkAsReadAsync(const std::wstring& accountId, const std::wstring& uid);
    static bool TestConnection(
        const MailAccountConfig& acc,
        const std::wstring& password,
        int& outUnreadCount,
        std::wstring& outErr);
    void OnHostMessage();

    void AddListener(void* token, std::function<void(const MailHeaderItem* newMail)> cb);
    void RemoveListener(void* token);

    std::vector<MailHeaderItem> UnreadHeaders() const;
    std::wstring LastError() const;

private:
    void StopWorker();
    void StartWorkerIfNeeded();
    void WorkerLoop();
    void PollAllAccounts();

    static bool FetchUnreadImapTls(
        const MailAccountConfig& acc,
        const std::wstring& password,
        std::vector<MailHeaderItem>& outItems,
        std::wstring& outErr);

    static std::wstring DecodeMimeHeaderValue(const std::string& raw);

    HWND m_hostHwnd = nullptr;
    const ConfigManager* m_config = nullptr;
    const SecretStore* m_secrets = nullptr;

    mutable std::mutex m_dataMtx;
    std::vector<MailHeaderItem> m_unread;
    std::wstring m_lastError;
    bool m_hasNewMailPending = false;
    MailHeaderItem m_latestNewMail;
    std::unordered_set<std::wstring> m_seenKeys;
    bool m_baselineInitialized = false;

    std::atomic<bool> m_stop{ false };
    std::atomic<bool> m_manualTrigger{ false };
    std::mutex m_cvMtx;
    std::condition_variable m_cv;
    std::thread m_worker;

    std::vector<std::pair<void*, std::function<void(const MailHeaderItem*)>>> m_listeners;
};

} // namespace lg
