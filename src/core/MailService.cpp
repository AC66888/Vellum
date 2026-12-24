#define SECURITY_WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <security.h>
#include <schannel.h>
#include <wincrypt.h>

#include "core/MailService.h"
#include "core/SecretStore.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstring>
#include <sstream>

namespace lg {

namespace {

// 纯原生 Winsock2 + Windows Schannel TLS 客户端（零 OpenSSL / 零第三方库）
class SchannelTlsSocket {
public:
    ~SchannelTlsSocket() { Close(); }

    bool Connect(const std::wstring& hostW, int port) {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            return false;
        }
        m_wsaStarted = true;

        std::string host = ConfigManager::WideToUtf8(hostW);
        std::string portStr = std::to_string(port);

        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;

        addrinfo* res = nullptr;
        if (getaddrinfo(host.c_str(), portStr.c_str(), &hints, &res) != 0 || !res) {
            return false;
        }

        for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
            SOCKET s = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
            if (s == INVALID_SOCKET) {
                continue;
            }
            DWORD timeoutMs = 8000;
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
            setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
            if (connect(s, p->ai_addr, static_cast<int>(p->ai_addrlen)) == 0) {
                m_sock = s;
                break;
            }
            closesocket(s);
        }
        freeaddrinfo(res);
        if (m_sock == INVALID_SOCKET) {
            return false;
        }

        SCHANNEL_CRED cred{};
        cred.dwVersion = SCHANNEL_CRED_VERSION;
        cred.dwFlags = SCH_CRED_NO_DEFAULT_CREDS | SCH_USE_STRONG_CRYPTO | SCH_CRED_AUTO_CRED_VALIDATION;

        if (AcquireCredentialsHandleW(nullptr, const_cast<LPWSTR>(UNISP_NAME_W), SECPKG_CRED_OUTBOUND,
                                      nullptr, &cred, nullptr, nullptr, &m_cred, nullptr) != SEC_E_OK) {
            return false;
        }
        m_hasCred = true;

        return PerformHandshake(hostW);
    }

    bool SendAll(const std::string& data) {
        if (!m_hasCtx) {
            return false;
        }
        size_t offset = 0;
        while (offset < data.size()) {
            size_t chunk = std::min<size_t>(data.size() - offset, m_sizes.cbMaximumMessage);
            std::vector<char> buf(m_sizes.cbHeader + chunk + m_sizes.cbTrailer);
            std::memcpy(buf.data() + m_sizes.cbHeader, data.data() + offset, chunk);

            SecBuffer sb[4]{};
            sb[0].BufferType = SECBUFFER_STREAM_HEADER;
            sb[0].pvBuffer = buf.data();
            sb[0].cbBuffer = m_sizes.cbHeader;
            sb[1].BufferType = SECBUFFER_DATA;
            sb[1].pvBuffer = buf.data() + m_sizes.cbHeader;
            sb[1].cbBuffer = static_cast<unsigned long>(chunk);
            sb[2].BufferType = SECBUFFER_STREAM_TRAILER;
            sb[2].pvBuffer = buf.data() + m_sizes.cbHeader + chunk;
            sb[2].cbBuffer = m_sizes.cbTrailer;
            sb[3].BufferType = SECBUFFER_EMPTY;

            SecBufferDesc sbd{ SECBUFFER_VERSION, 4, sb };
            if (EncryptMessage(&m_ctx, 0, &sbd, 0) != SEC_E_OK) {
                return false;
            }

            int total = static_cast<int>(sb[0].cbBuffer + sb[1].cbBuffer + sb[2].cbBuffer);
            int sent = 0;
            while (sent < total) {
                int n = send(m_sock, buf.data() + sent, total - sent, 0);
                if (n <= 0) {
                    return false;
                }
                sent += n;
            }
            offset += chunk;
        }
        return true;
    }

    bool RecvChunk(std::string& outPlain) {
        if (!m_hasCtx) {
            return false;
        }
        while (true) {
            if (!m_encryptedBuf.empty()) {
                SecBuffer sb[4]{};
                sb[0].BufferType = SECBUFFER_DATA;
                sb[0].pvBuffer = m_encryptedBuf.data();
                sb[0].cbBuffer = static_cast<unsigned long>(m_encryptedBuf.size());
                sb[1].BufferType = SECBUFFER_EMPTY;
                sb[2].BufferType = SECBUFFER_EMPTY;
                sb[3].BufferType = SECBUFFER_EMPTY;

                SecBufferDesc sbd{ SECBUFFER_VERSION, 4, sb };
                SECURITY_STATUS ss = DecryptMessage(&m_ctx, &sbd, 0, nullptr);
                if (ss == SEC_E_OK) {
                    bool gotData = false;
                    std::vector<char> extra;
                    for (int i = 0; i < 4; ++i) {
                        if (sb[i].BufferType == SECBUFFER_DATA && sb[i].cbBuffer > 0) {
                            outPlain.append(static_cast<const char*>(sb[i].pvBuffer), sb[i].cbBuffer);
                            gotData = true;
                        } else if (sb[i].BufferType == SECBUFFER_EXTRA && sb[i].cbBuffer > 0) {
                            extra.assign(static_cast<const char*>(sb[i].pvBuffer),
                                         static_cast<const char*>(sb[i].pvBuffer) + sb[i].cbBuffer);
                        }
                    }
                    m_encryptedBuf = std::move(extra);
                    if (gotData) {
                        return true;
                    }
                    continue;
                }
                if (ss == SEC_I_CONTEXT_EXPIRED) {
                    return false;
                }
                if (ss != SEC_E_INCOMPLETE_MESSAGE) {
                    return false;
                }
            }

            char tmp[8192];
            int n = recv(m_sock, tmp, sizeof(tmp), 0);
            if (n <= 0) {
                return false;
            }
            m_encryptedBuf.insert(m_encryptedBuf.end(), tmp, tmp + n);
        }
    }

    void Close() {
        if (m_hasCtx) {
            DeleteSecurityContext(&m_ctx);
            m_hasCtx = false;
        }
        if (m_hasCred) {
            FreeCredentialsHandle(&m_cred);
            m_hasCred = false;
        }
        if (m_sock != INVALID_SOCKET) {
            closesocket(m_sock);
            m_sock = INVALID_SOCKET;
        }
        if (m_wsaStarted) {
            WSACleanup();
            m_wsaStarted = false;
        }
    }

private:
    bool PerformHandshake(const std::wstring& hostW) {
        DWORD flags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY |
                      ISC_REQ_EXTENDED_ERROR | ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM;
        DWORD outFlags = 0;

        SecBuffer outBuf{ 0, SECBUFFER_TOKEN, nullptr };
        SecBufferDesc outDesc{ SECBUFFER_VERSION, 1, &outBuf };

        SECURITY_STATUS ss = InitializeSecurityContextW(
            &m_cred, nullptr, const_cast<LPWSTR>(hostW.c_str()), flags, 0, 0, nullptr, 0,
            &m_ctx, &outDesc, &outFlags, nullptr);

        if (ss != SEC_I_CONTINUE_NEEDED) {
            return false;
        }
        m_hasCtx = true;

        if (outBuf.cbBuffer > 0 && outBuf.pvBuffer) {
            int sent = send(m_sock, static_cast<const char*>(outBuf.pvBuffer), static_cast<int>(outBuf.cbBuffer), 0);
            FreeContextBuffer(outBuf.pvBuffer);
            if (sent <= 0) {
                return false;
            }
        }

        std::vector<char> ioBuf;
        while (ss == SEC_I_CONTINUE_NEEDED || ss == SEC_E_INCOMPLETE_MESSAGE) {
            if (ioBuf.empty() || ss == SEC_E_INCOMPLETE_MESSAGE) {
                char tmp[8192];
                int n = recv(m_sock, tmp, sizeof(tmp), 0);
                if (n <= 0) {
                    return false;
                }
                ioBuf.insert(ioBuf.end(), tmp, tmp + n);
            }

            SecBuffer inBufs[2]{};
            inBufs[0].BufferType = SECBUFFER_TOKEN;
            inBufs[0].pvBuffer = ioBuf.data();
            inBufs[0].cbBuffer = static_cast<unsigned long>(ioBuf.size());
            inBufs[1].BufferType = SECBUFFER_EMPTY;
            SecBufferDesc inDesc{ SECBUFFER_VERSION, 2, inBufs };

            outBuf = { 0, SECBUFFER_TOKEN, nullptr };
            outDesc = { SECBUFFER_VERSION, 1, &outBuf };

            ss = InitializeSecurityContextW(
                &m_cred, &m_ctx, const_cast<LPWSTR>(hostW.c_str()), flags, 0, 0, &inDesc, 0,
                nullptr, &outDesc, &outFlags, nullptr);

            if (outBuf.cbBuffer > 0 && outBuf.pvBuffer) {
                int sent = send(m_sock, static_cast<const char*>(outBuf.pvBuffer), static_cast<int>(outBuf.cbBuffer), 0);
                FreeContextBuffer(outBuf.pvBuffer);
                if (sent <= 0) {
                    return false;
                }
            }

            if (ss == SEC_E_INCOMPLETE_MESSAGE) {
                continue;
            }
            if (ss == SEC_E_OK || ss == SEC_I_CONTINUE_NEEDED) {
                if (inBufs[1].BufferType == SECBUFFER_EXTRA && inBufs[1].cbBuffer > 0) {
                    size_t extraLen = inBufs[1].cbBuffer;
                    std::vector<char> rem(ioBuf.end() - static_cast<std::ptrdiff_t>(extraLen), ioBuf.end());
                    ioBuf = std::move(rem);
                } else {
                    ioBuf.clear();
                }
            } else {
                return false;
            }
        }

        if (!ioBuf.empty()) {
            m_encryptedBuf = std::move(ioBuf);
        }
        return QueryContextAttributesW(&m_ctx, SECPKG_ATTR_STREAM_SIZES, &m_sizes) == SEC_E_OK;
    }

    SOCKET m_sock = INVALID_SOCKET;
    bool m_wsaStarted = false;
    CredHandle m_cred{};
    bool m_hasCred = false;
    CtxtHandle m_ctx{};
    bool m_hasCtx = false;
    SecPkgContext_StreamSizes m_sizes{};
    std::vector<char> m_encryptedBuf;
};

std::string ReadUntilTagged(SchannelTlsSocket& tls, std::string& buffer, const std::string& tagPrefix) {
    while (buffer.find(tagPrefix) == std::string::npos) {
        if (!tls.RecvChunk(buffer)) {
            break;
        }
        if (buffer.size() > 512 * 1024) {
            break;
        }
    }
    size_t pos = buffer.find(tagPrefix);
    if (pos == std::string::npos) {
        std::string all = std::move(buffer);
        buffer.clear();
        return all;
    }
    size_t lineEnd = buffer.find("\r\n", pos);
    if (lineEnd == std::string::npos) {
        tls.RecvChunk(buffer);
        lineEnd = buffer.find("\r\n", pos);
    }
    size_t cut = (lineEnd == std::string::npos) ? buffer.size() : (lineEnd + 2);
    std::string resp = buffer.substr(0, cut);
    buffer.erase(0, cut);
    return resp;
}

std::string EscapeImapString(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        if (c == '\\' || c == '"') {
            out.push_back('\\');
        }
        out.push_back(c);
    }
    return out;
}

std::wstring BytesToWideCodePage(const std::string& bytes, const std::string& charset) {
    UINT cp = CP_UTF8;
    std::string cs = charset;
    std::transform(cs.begin(), cs.end(), cs.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (cs.find("gb18030") != std::string::npos) {
        cp = 54936;
    } else if (cs.find("gb") != std::string::npos) {
        cp = 936;
    } else if (cs.find("iso-8859-1") != std::string::npos) {
        cp = 28591;
    }
    if (bytes.empty()) {
        return {};
    }
    int len = MultiByteToWideChar(cp, 0, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    if (len <= 0) {
        return ConfigManager::Utf8ToWide(bytes);
    }
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(cp, 0, bytes.data(), static_cast<int>(bytes.size()), out.data(), len);
    return out;
}

std::wstring CleanBodySnippet(const std::string& rawBody) {
    std::string plain;
    plain.reserve(std::min<size_t>(rawBody.size(), 512));
    bool inTag = false;
    bool prevSpace = false;
    for (char ch : rawBody) {
        if (ch == '<') { inTag = true; continue; }
        if (ch == '>') { inTag = false; continue; }
        if (inTag) continue;
        if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ') {
            if (!prevSpace && !plain.empty()) {
                plain.push_back(' ');
                prevSpace = true;
            }
            continue;
        }
        prevSpace = false;
        plain.push_back(ch);
        if (plain.size() >= 240) break;
    }
    if (plain.empty()) return {};
    // 优先按 UTF-8 解析；若含非法 UTF-8 字节则回退 GBK
    int uLen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, plain.data(), static_cast<int>(plain.size()), nullptr, 0);
    if (uLen > 0) {
        std::wstring w(static_cast<size_t>(uLen), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, plain.data(), static_cast<int>(plain.size()), w.data(), uLen);
        return w;
    }
    return BytesToWideCodePage(plain, "gb18030");
}

} // namespace

MailService::~MailService() {
    Shutdown();
}

void MailService::Initialize(HWND hostHwnd, const ConfigManager& config, const SecretStore& secrets) {
    Shutdown();
    m_hostHwnd = hostHwnd;
    m_config = &config;
    m_secrets = &secrets;
    ReloadConfig();
}

void MailService::Shutdown() {
    StopWorker();
    m_listeners.clear();
    m_hostHwnd = nullptr;
    m_config = nullptr;
    m_secrets = nullptr;
}

void MailService::StopWorker() {
    m_stop.store(true, std::memory_order_release);
    m_cv.notify_all();
    if (m_worker.joinable()) {
        m_worker.join();
    }
}

void MailService::ReloadConfig() {
    StopWorker();
    {
        std::lock_guard<std::mutex> lock(m_dataMtx);
        m_unread.clear();
        m_lastError.clear();
        m_seenKeys.clear();
        m_baselineInitialized = false;
        m_hasNewMailPending = false;
    }
    StartWorkerIfNeeded();
    if (m_hostHwnd) {
        PostMessageW(m_hostHwnd, kMsgMailUpdated, 0, 0);
    }
}

void MailService::StartWorkerIfNeeded() {
    if (!m_config || m_config->Config().mailAccounts.empty()) {
        // 未绑定任何邮箱时不启动后台线程（0 内存、0 网络开销）
        return;
    }
    m_stop.store(false, std::memory_order_release);
    m_worker = std::thread(&MailService::WorkerLoop, this);
}

void MailService::RefreshNow() {
    if (!m_config || m_config->Config().mailAccounts.empty()) {
        return;
    }
    m_manualTrigger.store(true, std::memory_order_release);
    m_cv.notify_one();
}

void MailService::MarkAsReadAsync(const std::wstring& accountId, const std::wstring& uid) {
    if (!m_config || !m_secrets || accountId.empty() || uid.empty()) {
        return;
    }
    MailAccountConfig accCopy{};
    bool found = false;
    for (const auto& a : m_config->Config().mailAccounts) {
        if (a.id == accountId) {
            accCopy = a;
            found = true;
            break;
        }
    }
    if (!found) return;
    const std::wstring pass = m_secrets->GetSecret(accountId);
    {
        std::lock_guard<std::mutex> lock(m_dataMtx);
        for (auto& m : m_unread) {
            if (m.accountId == accountId && m.uid == uid) {
                m.isUnread = false;
                break;
            }
        }
    }
    if (m_hostHwnd) {
        PostMessageW(m_hostHwnd, kMsgMailUpdated, 0, 0);
    }
    std::thread([accCopy, pass, uid]() {
        SchannelTlsSocket tls;
        if (!tls.Connect(accCopy.imapHost, accCopy.imapPort > 0 ? accCopy.imapPort : 993)) {
            return;
        }
        std::string rx;
        if (!tls.RecvChunk(rx) || rx.find("* OK") == std::string::npos) return;
        rx.clear();
        const std::string emailUtf8 = EscapeImapString(ConfigManager::WideToUtf8(accCopy.email));
        const std::string passUtf8 = EscapeImapString(ConfigManager::WideToUtf8(pass));
        if (!tls.SendAll("M001 LOGIN \"" + emailUtf8 + "\" \"" + passUtf8 + "\"\r\n")) return;
        if (ReadUntilTagged(tls, rx, "M001 ").find("M001 OK") == std::string::npos) return;
        tls.SendAll("M002 ID (\"name\" \"LiquidGlass\" \"version\" \"1.0\" \"vendor\" \"LiquidGlass\")\r\n");
        ReadUntilTagged(tls, rx, "M002 ");
        if (!tls.SendAll("M003 SELECT INBOX\r\n")) return;
        if (ReadUntilTagged(tls, rx, "M003 ").find("M003 OK") == std::string::npos) return;
        const std::string uidUtf8 = ConfigManager::WideToUtf8(uid);
        tls.SendAll("M004 UID STORE " + uidUtf8 + " +FLAGS (\\Seen)\r\n");
        ReadUntilTagged(tls, rx, "M004 ");
        tls.SendAll("M005 LOGOUT\r\n");
    }).detach();
}

bool MailService::TestConnection(
    const MailAccountConfig& acc,
    const std::wstring& password,
    int& outUnreadCount,
    std::wstring& outErr)
{
    outUnreadCount = 0;
    outErr.clear();
    if (acc.imapHost.empty() || acc.email.empty() || password.empty()) {
        outErr = L"请填写服务器、邮箱账号和授权码";
        return false;
    }
    SchannelTlsSocket tls;
    if (!tls.Connect(acc.imapHost, acc.imapPort > 0 ? acc.imapPort : 993)) {
        outErr = L"无法建立 TLS 993 连接，请检查主机与网络";
        return false;
    }
    std::string rx;
    if (!tls.RecvChunk(rx) || rx.find("* OK") == std::string::npos) {
        outErr = L"IMAP 服务器握手异常";
        return false;
    }
    rx.clear();
    const std::string emailUtf8 = EscapeImapString(ConfigManager::WideToUtf8(acc.email));
    const std::string passUtf8 = EscapeImapString(ConfigManager::WideToUtf8(password));
    if (!tls.SendAll("T001 LOGIN \"" + emailUtf8 + "\" \"" + passUtf8 + "\"\r\n")) {
        outErr = L"登录指令发送失败";
        return false;
    }
    const std::string loginResp = ReadUntilTagged(tls, rx, "T001 ");
    if (loginResp.find("T001 OK") == std::string::npos) {
        outErr = L"认证失败：请检查邮箱账号与 IMAP 授权码";
        return false;
    }
    // 网易 163/126 必须发送 IMAP ID，否则 SELECT INBOX 会被拒绝（Unsafe Login）
    tls.SendAll("T002 ID (\"name\" \"LiquidGlass\" \"version\" \"1.0\" \"vendor\" \"LiquidGlass\")\r\n");
    ReadUntilTagged(tls, rx, "T002 ");

    if (!tls.SendAll("T003 SELECT INBOX\r\n")) {
        outErr = L"发送 SELECT INBOX 失败";
        return false;
    }
    const std::string selResp = ReadUntilTagged(tls, rx, "T003 ");
    if (selResp.find("T003 OK") == std::string::npos) {
        outErr = L"无法打开收件箱（请确认已开启 IMAP 服务）";
        return false;
    }
    if (tls.SendAll("T004 UID SEARCH UNSEEN\r\n")) {
        const std::string sr = ReadUntilTagged(tls, rx, "T004 ");
        size_t sPos = sr.find("* SEARCH");
        if (sPos != std::string::npos) {
            size_t eol = sr.find("\r\n", sPos);
            std::string line = sr.substr(sPos + 8, eol == std::string::npos ? std::string::npos : (eol - sPos - 8));
            std::istringstream iss(line);
            std::string tok;
            while (iss >> tok) {
                if (!tok.empty() && std::all_of(tok.begin(), tok.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
                    ++outUnreadCount;
                }
            }
        }
    }
    tls.SendAll("T005 LOGOUT\r\n");
    return true;
}

void MailService::AddListener(void* token, std::function<void(const MailHeaderItem* newMail)> cb) {
    RemoveListener(token);
    m_listeners.emplace_back(token, std::move(cb));
}

void MailService::RemoveListener(void* token) {
    m_listeners.erase(
        std::remove_if(m_listeners.begin(), m_listeners.end(), [token](const auto& p) { return p.first == token; }),
        m_listeners.end());
}

void MailService::OnHostMessage() {
    MailHeaderItem newMail;
    bool hasNew = false;
    {
        std::lock_guard<std::mutex> lock(m_dataMtx);
        if (m_hasNewMailPending) {
            newMail = m_latestNewMail;
            hasNew = true;
            m_hasNewMailPending = false;
        }
    }

    auto copy = m_listeners;
    for (const auto& [tok, cb] : copy) {
        if (cb) {
            cb(hasNew ? &newMail : nullptr);
        }
    }
}

std::vector<MailHeaderItem> MailService::UnreadHeaders() const {
    std::lock_guard<std::mutex> lock(m_dataMtx);
    return m_unread;
}

std::wstring MailService::LastError() const {
    std::lock_guard<std::mutex> lock(m_dataMtx);
    return m_lastError;
}

std::wstring MailService::DecodeMimeHeaderValue(const std::string& raw) {
    std::wstring result;
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t start = raw.find("=?", pos);
        if (start == std::string::npos) {
            result += ConfigManager::Utf8ToWide(raw.substr(pos));
            break;
        }
        if (start > pos) {
            std::string gap = raw.substr(pos, start - pos);
            if (gap.find_first_not_of(" \t\r\n") != std::string::npos) {
                result += ConfigManager::Utf8ToWide(gap);
            }
        }
        size_t q1 = raw.find('?', start + 2);
        if (q1 == std::string::npos) {
            result += ConfigManager::Utf8ToWide(raw.substr(start));
            break;
        }
        size_t q2 = raw.find('?', q1 + 1);
        if (q2 == std::string::npos) {
            result += ConfigManager::Utf8ToWide(raw.substr(start));
            break;
        }
        size_t end = raw.find("?=", q2 + 1);
        if (end == std::string::npos) {
            result += ConfigManager::Utf8ToWide(raw.substr(start));
            break;
        }

        std::string charset = raw.substr(start + 2, q1 - (start + 2));
        char enc = static_cast<char>(std::toupper(static_cast<unsigned char>(raw[q1 + 1])));
        std::string payload = raw.substr(q2 + 1, end - (q2 + 1));

        std::string decoded;
        if (enc == 'B') {
            DWORD outLen = 0;
            if (CryptStringToBinaryA(payload.c_str(), static_cast<DWORD>(payload.size()),
                                     CRYPT_STRING_BASE64, nullptr, &outLen, nullptr, nullptr) && outLen > 0) {
                decoded.resize(outLen);
                CryptStringToBinaryA(payload.c_str(), static_cast<DWORD>(payload.size()),
                                     CRYPT_STRING_BASE64, reinterpret_cast<BYTE*>(decoded.data()), &outLen, nullptr, nullptr);
                decoded.resize(outLen);
            }
        } else if (enc == 'Q') {
            for (size_t i = 0; i < payload.size(); ++i) {
                if (payload[i] == '_') {
                    decoded.push_back(' ');
                } else if (payload[i] == '=' && i + 2 < payload.size()) {
                    unsigned int val = 0;
                    if (sscanf_s(payload.substr(i + 1, 2).c_str(), "%x", &val) == 1) {
                        decoded.push_back(static_cast<char>(val));
                        i += 2;
                    }
                } else {
                    decoded.push_back(payload[i]);
                }
            }
        }

        result += BytesToWideCodePage(decoded, charset);
        pos = end + 2;
    }
    return result;
}

bool MailService::FetchUnreadImapTls(
    const MailAccountConfig& acc,
    const std::wstring& password,
    std::vector<MailHeaderItem>& outItems,
    std::wstring& outErr) {
    SchannelTlsSocket tls;
    if (!tls.Connect(acc.imapHost, acc.imapPort > 0 ? acc.imapPort : 993)) {
        outErr = L"TLS 连接失败";
        return false;
    }

    std::string rx;
    // 读取服务端欢迎行
    if (!tls.RecvChunk(rx) || rx.find("* OK") == std::string::npos) {
        outErr = L"IMAP 握手失败";
        return false;
    }
    rx.clear();

    std::string emailUtf8 = EscapeImapString(ConfigManager::WideToUtf8(acc.email));
    std::string passUtf8 = EscapeImapString(ConfigManager::WideToUtf8(password));
    if (!tls.SendAll("A001 LOGIN \"" + emailUtf8 + "\" \"" + passUtf8 + "\"\r\n")) {
        outErr = L"登录发送失败";
        return false;
    }
    std::string loginResp = ReadUntilTagged(tls, rx, "A001 ");
    if (loginResp.find("A001 OK") == std::string::npos) {
        outErr = L"邮箱认证失败（请检查授权码）";
        return false;
    }

    // 网易 163/126 等邮局要求登录进入收件箱前发送标准 RFC 2971 IMAP ID，防止 Unsafe Login 拒绝
    tls.SendAll("A001B ID (\"name\" \"LiquidGlass\" \"version\" \"1.0\" \"vendor\" \"LiquidGlass\")\r\n");
    ReadUntilTagged(tls, rx, "A001B ");

    if (!tls.SendAll("A002 SELECT INBOX\r\n")) {
        return false;
    }
    std::string selResp = ReadUntilTagged(tls, rx, "A002 ");
    if (selResp.find("A002 OK") == std::string::npos) {
        outErr = L"无法打开收件箱";
        return false;
    }

    auto parseSearchUids = [](const std::string& sr) {
        std::vector<std::string> res;
        size_t sPos = sr.find("* SEARCH");
        if (sPos != std::string::npos) {
            size_t eol = sr.find("\r\n", sPos);
            std::string line = sr.substr(sPos + 8, eol == std::string::npos ? std::string::npos : (eol - sPos - 8));
            std::istringstream iss(line);
            std::string tok;
            while (iss >> tok) {
                if (!tok.empty() && std::all_of(tok.begin(), tok.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
                    res.push_back(tok);
                }
            }
        }
        return res;
    };

    std::unordered_set<std::string> unseenSet;
    if (tls.SendAll("A003A UID SEARCH UNSEEN\r\n")) {
        for (const auto& u : parseSearchUids(ReadUntilTagged(tls, rx, "A003A "))) {
            unseenSet.insert(u);
        }
    }

    if (!tls.SendAll("A003B UID SEARCH ALL\r\n")) {
        return false;
    }
    std::vector<std::string> uids = parseSearchUids(ReadUntilTagged(tls, rx, "A003B "));

    // 拉取最近 15 封邮件（含已读/未读状态与轻量正文摘要）
    if (!uids.empty()) {
        size_t startIdx = (uids.size() > 15) ? (uids.size() - 15) : 0;
        std::string uidList;
        for (size_t i = startIdx; i < uids.size(); ++i) {
            if (!uidList.empty()) {
                uidList.push_back(',');
            }
            uidList += uids[i];
        }

        if (tls.SendAll("A004 UID FETCH " + uidList + " (UID FLAGS BODY.PEEK[HEADER.FIELDS (FROM SUBJECT DATE)] BODY.PEEK[TEXT]<0.1024>)\r\n")) {
            std::string fetchResp = ReadUntilTagged(tls, rx, "A004 ");
            size_t cur = 0;
            while ((cur = fetchResp.find("* ", cur)) != std::string::npos) {
                size_t nextStar = fetchResp.find("\r\n* ", cur + 2);
                size_t blockEnd = (nextStar == std::string::npos) ? fetchResp.find("A004 ", cur) : nextStar;
                std::string block = fetchResp.substr(cur, blockEnd == std::string::npos ? std::string::npos : (blockEnd - cur));
                cur = (nextStar == std::string::npos) ? fetchResp.size() : (nextStar + 2);

                MailHeaderItem item;
                item.accountId = acc.id;
                item.accountLabel = acc.label;
                item.webmailUrl = acc.webmailUrl;

                size_t uidPos = block.find("UID ");
                std::string uidAscii;
                if (uidPos != std::string::npos) {
                    size_t uEnd = block.find_first_not_of("0123456789", uidPos + 4);
                    uidAscii = block.substr(uidPos + 4, uEnd - (uidPos + 4));
                    item.uid = ConfigManager::Utf8ToWide(uidAscii);
                }
                item.isUnread = unseenSet.contains(uidAscii) || (block.find("\\Seen") == std::string::npos);

                // 提取 BODY[TEXT]<0> 轻量摘要片段
                size_t bodyTag = block.find("BODY[TEXT]");
                if (bodyTag != std::string::npos) {
                    size_t bLineEnd = block.find("\r\n", bodyTag);
                    if (bLineEnd != std::string::npos && bLineEnd + 2 < block.size()) {
                        std::string rawSnippet = block.substr(bLineEnd + 2, std::min<size_t>(900, block.size() - (bLineEnd + 2)));
                        item.snippet = CleanBodySnippet(rawSnippet);
                    }
                }

                // 展开折行头并提取 From / Subject / Date
                std::string headerPart = (bodyTag != std::string::npos) ? block.substr(0, bodyTag) : block;
                std::istringstream iss(headerPart);
                std::string line, curKey, curVal;
                auto commitHeader = [&]() {
                    if (curKey == "from") {
                        item.from = DecodeMimeHeaderValue(curVal);
                    } else if (curKey == "subject") {
                        item.subject = DecodeMimeHeaderValue(curVal);
                    } else if (curKey == "date") {
                        item.dateText = ConfigManager::Utf8ToWide(curVal.substr(0, std::min<size_t>(curVal.size(), 22)));
                    }
                    curKey.clear();
                    curVal.clear();
                };

                while (std::getline(iss, line)) {
                    if (!line.empty() && line.back() == '\r') {
                        line.pop_back();
                    }
                    if (!line.empty() && (line[0] == ' ' || line[0] == '\t') && !curKey.empty()) {
                        curVal += line.substr(line.find_first_not_of(" \t"));
                        continue;
                    }
                    commitHeader();
                    size_t colon = line.find(':');
                    if (colon != std::string::npos && colon < 16) {
                        std::string k = line.substr(0, colon);
                        std::transform(k.begin(), k.end(), k.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        if (k == "from" || k == "subject" || k == "date") {
                            curKey = k;
                            size_t vStart = line.find_first_not_of(" \t", colon + 1);
                            curVal = (vStart == std::string::npos) ? "" : line.substr(vStart);
                        }
                    }
                }
                commitHeader();

                if (!item.uid.empty()) {
                    if (item.subject.empty()) {
                        item.subject = L"(无主题)";
                    }
                    if (item.from.empty()) {
                        item.from = acc.label;
                    }
                    outItems.push_back(std::move(item));
                }
            }
            std::reverse(outItems.begin(), outItems.end());
        }
    }

    tls.SendAll("A005 LOGOUT\r\n");
    return true;
}

void MailService::PollAllAccounts() {
    if (!m_config || !m_secrets) {
        return;
    }

    auto accounts = m_config->Config().mailAccounts;
    std::vector<MailHeaderItem> aggregated;
    std::wstring anyErr;

    for (const auto& acc : accounts) {
        if (m_stop.load(std::memory_order_acquire)) {
            return;
        }
        std::wstring pass = m_secrets->GetSecret(acc.id);
        std::vector<MailHeaderItem> items;
        std::wstring err;
        if (FetchUnreadImapTls(acc, pass, items, err)) {
            for (auto& it : items) {
                aggregated.push_back(std::move(it));
            }
        } else if (anyErr.empty()) {
            anyErr = acc.label + L": " + err;
        }
    }

    {
        std::lock_guard<std::mutex> lock(m_dataMtx);
        for (const auto& item : aggregated) {
            std::wstring key = item.accountId + L":" + item.uid;
            if (m_seenKeys.insert(key).second && m_baselineInitialized) {
                m_latestNewMail = item;
                m_hasNewMailPending = true;
            }
        }
        m_baselineInitialized = true;
        m_unread = std::move(aggregated);
        m_lastError = std::move(anyErr);
    }

    if (m_hostHwnd && !m_stop.load(std::memory_order_acquire)) {
        PostMessageW(m_hostHwnd, kMsgMailUpdated, 0, 0);
    }
}

void MailService::WorkerLoop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    while (!m_stop.load(std::memory_order_acquire)) {
        PollAllAccounts();
        if (m_stop.load(std::memory_order_acquire)) {
            break;
        }

        int mins = m_config ? std::clamp(m_config->Config().mailRefreshMinutes, 1, 60) : 3;
        std::unique_lock<std::mutex> lock(m_cvMtx);
        m_cv.wait_for(lock, std::chrono::minutes(mins), [this]() {
            return m_stop.load(std::memory_order_acquire) ||
                   m_manualTrigger.exchange(false, std::memory_order_acq_rel);
        });
    }
}

} // namespace lg
