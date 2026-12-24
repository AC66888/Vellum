#include "core/AccountDialogs.h"
#include "core/AppContext.h"
#include "core/ConfigManager.h"
#include "core/MailService.h"
#include "core/QuotaService.h"
#include "core/SecretStore.h"

#include <dwmapi.h>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>

namespace lg {

namespace {

constexpr COLORREF kDlgBg = RGB(18, 18, 22);
constexpr COLORREF kCtrlBg = RGB(30, 30, 36);
constexpr COLORREF kTextFg = RGB(245, 245, 247);
constexpr COLORREF kSubFg = RGB(158, 158, 166);
constexpr UINT kMsgTestDone = WM_APP + 310;

std::wstring GetCtrlText(HWND h) {
    if (!h) return {};
    int len = GetWindowTextLengthW(h);
    if (len <= 0) return {};
    std::wstring s(static_cast<size_t>(len), L'\0');
    GetWindowTextW(h, s.data(), len + 1);
    return s;
}

std::wstring MakeUniqueId(const wchar_t* prefix) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    wchar_t buf[64]{};
    swprintf_s(buf, L"%ls_%lld", prefix, static_cast<long long>(ms));
    return buf;
}

void ApplyDarkTitleBar(HWND hwnd) {
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
}

// ========================== 绑定邮箱深色对话框 ==========================
struct MailDlgState {
    AppContext* ctx = nullptr;
    HWND hwnd = nullptr;
    HFONT font = nullptr;
    HBRUSH bgBrush = nullptr;
    HBRUSH editBrush = nullptr;

    HWND cbPreset = nullptr;
    HWND edLabel = nullptr;
    HWND edHost = nullptr;
    HWND edPort = nullptr;
    HWND edEmail = nullptr;
    HWND edPass = nullptr;
    HWND chkShowPass = nullptr;
    HWND stStatus = nullptr;
    HWND btnTest = nullptr;
    HWND btnSave = nullptr;
    HWND btnCancel = nullptr;

    std::wstring webmailUrl = L"https://mail.qq.com";
    bool testing = false;
    bool testPassed = false;
    bool saved = false;
    bool closed = false;
};

struct MailTestResult {
    bool ok = false;
    int unread = 0;
    std::wstring err;
};

void ApplyMailPreset(MailDlgState* st, int idx) {
    if (!st) return;
    switch (idx) {
    case 0: // QQ 邮箱
        SetWindowTextW(st->edLabel, L"QQ 邮箱");
        SetWindowTextW(st->edHost, L"imap.qq.com");
        SetWindowTextW(st->edPort, L"993");
        st->webmailUrl = L"https://mail.qq.com";
        break;
    case 1: // 网易 163
        SetWindowTextW(st->edLabel, L"网易 163");
        SetWindowTextW(st->edHost, L"imap.163.com");
        SetWindowTextW(st->edPort, L"993");
        st->webmailUrl = L"https://mail.163.com";
        break;
    case 2: // Gmail
        SetWindowTextW(st->edLabel, L"Gmail");
        SetWindowTextW(st->edHost, L"imap.gmail.com");
        SetWindowTextW(st->edPort, L"993");
        st->webmailUrl = L"https://mail.google.com";
        break;
    case 3: // Outlook / Hotmail
        SetWindowTextW(st->edLabel, L"Outlook");
        SetWindowTextW(st->edHost, L"outlook.office365.com");
        SetWindowTextW(st->edPort, L"993");
        st->webmailUrl = L"https://outlook.live.com/mail/";
        break;
    default: // 自定义 IMAP
        SetWindowTextW(st->edLabel, L"自定义邮箱");
        SetWindowTextW(st->edHost, L"");
        SetWindowTextW(st->edPort, L"993");
        st->webmailUrl = L"";
        break;
    }
    st->testPassed = false;
    EnableWindow(st->btnSave, FALSE);
    SetWindowTextW(st->stStatus, L"请填写邮箱与 IMAP 授权码后点击「测试连接」验证");
}

LRESULT CALLBACK MailDlgWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<MailDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = static_cast<MailDlgState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        if (st) st->hwnd = hwnd;
        return TRUE;
    }
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);

    switch (msg) {
    case WM_CTLCOLORSTATIC: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetBkColor(hdc, kDlgBg);
        SetTextColor(hdc, (reinterpret_cast<HWND>(lParam) == st->stStatus) ? RGB(100, 210, 255) : kSubFg);
        return reinterpret_cast<LRESULT>(st->bgBrush);
    }
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetBkColor(hdc, kCtrlBg);
        SetTextColor(hdc, kTextFg);
        return reinterpret_cast<LRESULT>(st->editBrush);
    }
    case WM_ERASEBKGND: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, st->bgBrush);
        return 1;
    }
    case WM_COMMAND: {
        const WORD id = LOWORD(wParam);
        const WORD code = HIWORD(wParam);
        if (id == 101 && code == CBN_SELCHANGE) {
            int sel = static_cast<int>(SendMessageW(st->cbPreset, CB_GETCURSEL, 0, 0));
            ApplyMailPreset(st, sel);
            return 0;
        }
        if (id == 107 && code == BN_CLICKED) {
            const bool show = (SendMessageW(st->chkShowPass, BM_GETCHECK, 0, 0) == BST_CHECKED);
            SendMessageW(st->edPass, EM_SETPASSWORDCHAR, show ? 0 : L'•', 0);
            InvalidateRect(st->edPass, nullptr, TRUE);
            return 0;
        }
        if (id == 201 && code == BN_CLICKED && !st->testing) {
            MailAccountConfig acc{};
            acc.label = GetCtrlText(st->edLabel);
            acc.imapHost = GetCtrlText(st->edHost);
            acc.imapPort = std::max(1, _wtoi(GetCtrlText(st->edPort).c_str()));
            acc.email = GetCtrlText(st->edEmail);
            std::wstring pass = GetCtrlText(st->edPass);
            if (acc.imapHost.empty() || acc.email.empty() || pass.empty()) {
                SetWindowTextW(st->stStatus, L"请先完整填写 IMAP 服务器、邮箱账号与授权码");
                return 0;
            }
            st->testing = true;
            st->testPassed = false;
            EnableWindow(st->btnTest, FALSE);
            EnableWindow(st->btnSave, FALSE);
            SetWindowTextW(st->stStatus, L"正在通过 TLS 993 测试连接...");
            HWND targetHwnd = hwnd;
            std::thread([targetHwnd, acc, pass]() {
                auto* res = new MailTestResult();
                res->ok = MailService::TestConnection(acc, pass, res->unread, res->err);
                if (!PostMessageW(targetHwnd, kMsgTestDone, 0, reinterpret_cast<LPARAM>(res))) {
                    delete res;
                }
            }).detach();
            return 0;
        }
        if (id == 202 && code == BN_CLICKED && st->testPassed && st->ctx) {
            MailAccountConfig acc{};
            acc.id = MakeUniqueId(L"mail");
            acc.label = GetCtrlText(st->edLabel);
            if (acc.label.empty()) acc.label = GetCtrlText(st->edEmail);
            acc.imapHost = GetCtrlText(st->edHost);
            acc.imapPort = std::max(1, _wtoi(GetCtrlText(st->edPort).c_str()));
            acc.email = GetCtrlText(st->edEmail);
            acc.webmailUrl = st->webmailUrl;
            const std::wstring pass = GetCtrlText(st->edPass);

            st->ctx->Secrets().SetSecret(acc.id, pass);
            st->ctx->Secrets().Save();
            st->ctx->ConfigMgr().Config().mailAccounts.push_back(std::move(acc));
            st->ctx->ConfigMgr().Save();
            st->ctx->Mail().ReloadConfig();
            st->saved = true;
            st->closed = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == 203 && code == BN_CLICKED) {
            st->closed = true;
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    }
    case kMsgTestDone: {
        std::unique_ptr<MailTestResult> res(reinterpret_cast<MailTestResult*>(lParam));
        st->testing = false;
        EnableWindow(st->btnTest, TRUE);
        if (res && res->ok) {
            st->testPassed = true;
            EnableWindow(st->btnSave, TRUE);
            wchar_t okBuf[128]{};
            swprintf_s(okBuf, L"连接成功！收件箱当前未读 %d 封，可点击「保存」完成绑定", res->unread);
            SetWindowTextW(st->stStatus, okBuf);
        } else {
            st->testPassed = false;
            EnableWindow(st->btnSave, FALSE);
            std::wstring msgText = L"连接失败：" + (res && !res->err.empty() ? res->err : L"未知错误");
            SetWindowTextW(st->stStatus, msgText.c_str());
        }
        return 0;
    }
    case WM_CLOSE:
        st->closed = true;
        DestroyWindow(hwnd);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ========================== 添加 AI 账号深色对话框 ==========================
struct AiDlgState {
    AppContext* ctx = nullptr;
    HWND hwnd = nullptr;
    HFONT font = nullptr;
    HBRUSH bgBrush = nullptr;
    HBRUSH editBrush = nullptr;

    HWND cbPreset = nullptr;
    HWND edName = nullptr;
    HWND lblEndpoint = nullptr;
    HWND edEndpoint = nullptr;
    HWND lblKey = nullptr;
    HWND edKey = nullptr;
    HWND chkShowKey = nullptr;
    HWND lblExtra = nullptr;
    HWND edExtra = nullptr; // 自定义 JSONPath（如 data.balance）或订阅周期小时数（5/24/168/720）
    HWND stStatus = nullptr;
    HWND btnTest = nullptr;
    HWND btnSave = nullptr;
    HWND btnCancel = nullptr;

    int mode = 0;
    std::wstring presetKey = L"deepseek";
    std::wstring unit = L"¥";
    bool testing = false;
    bool testPassed = false;
    bool saved = false;
    bool closed = false;
};

void ApplyAiPreset(AiDlgState* st, int idx) {
    if (!st) return;
    switch (idx) {
    case 0: // DeepSeek
        st->mode = 0; st->presetKey = L"deepseek"; st->unit = L"¥";
        SetWindowTextW(st->edName, L"DeepSeek");
        SetWindowTextW(st->lblEndpoint, L"API 地址:");
        SetWindowTextW(st->edEndpoint, L"https://api.deepseek.com");
        SetWindowTextW(st->lblKey, L"API Key:");
        SetWindowTextW(st->lblExtra, L"备注/路径:");
        SetWindowTextW(st->edExtra, L"");
        EnableWindow(st->edKey, TRUE);
        st->testPassed = false;
        EnableWindow(st->btnSave, FALSE);
        SetWindowTextW(st->stStatus, L"粘贴 DeepSeek API Key 后点击「测试拉取」验证余额");
        break;
    case 1: // OpenRouter
        st->mode = 0; st->presetKey = L"openrouter"; st->unit = L"$";
        SetWindowTextW(st->edName, L"OpenRouter");
        SetWindowTextW(st->lblEndpoint, L"API 地址:");
        SetWindowTextW(st->edEndpoint, L"https://openrouter.ai");
        SetWindowTextW(st->lblKey, L"API Key:");
        SetWindowTextW(st->lblExtra, L"备注/路径:");
        SetWindowTextW(st->edExtra, L"");
        EnableWindow(st->edKey, TRUE);
        st->testPassed = false;
        EnableWindow(st->btnSave, FALSE);
        SetWindowTextW(st->stStatus, L"粘贴 OpenRouter API Key 后点击「测试拉取」验证额度");
        break;
    case 2: // 硅基流动
        st->mode = 0; st->presetKey = L"siliconflow"; st->unit = L"¥";
        SetWindowTextW(st->edName, L"硅基流动");
        SetWindowTextW(st->lblEndpoint, L"API 地址:");
        SetWindowTextW(st->edEndpoint, L"https://api.siliconflow.cn");
        SetWindowTextW(st->lblKey, L"API Key:");
        SetWindowTextW(st->lblExtra, L"备注/路径:");
        SetWindowTextW(st->edExtra, L"");
        EnableWindow(st->edKey, TRUE);
        st->testPassed = false;
        EnableWindow(st->btnSave, FALSE);
        SetWindowTextW(st->stStatus, L"粘贴硅基流动 API Key 后点击「测试拉取」验证余额");
        break;
    case 3: // OneAPI / NewAPI 中转站
        st->mode = 0; st->presetKey = L"oneapi"; st->unit = L"$";
        SetWindowTextW(st->edName, L"OneAPI 中转站");
        SetWindowTextW(st->lblEndpoint, L"Base URL:");
        SetWindowTextW(st->edEndpoint, L"https://your-oneapi.example.com");
        SetWindowTextW(st->lblKey, L"API Key:");
        SetWindowTextW(st->lblExtra, L"备注/路径:");
        SetWindowTextW(st->edExtra, L"");
        EnableWindow(st->edKey, TRUE);
        st->testPassed = false;
        EnableWindow(st->btnSave, FALSE);
        SetWindowTextW(st->stStatus, L"填写中转站地址与 Key 后点击「测试拉取」");
        break;
    case 4: // 自定义 JSONPath
        st->mode = 1; st->presetKey = L"custom"; st->unit = L"$";
        SetWindowTextW(st->edName, L"自定义 API");
        SetWindowTextW(st->lblEndpoint, L"完整 URL:");
        SetWindowTextW(st->edEndpoint, L"https://");
        SetWindowTextW(st->lblKey, L"API Key:");
        SetWindowTextW(st->lblExtra, L"余额路径:");
        SetWindowTextW(st->edExtra, L"data.balance");
        EnableWindow(st->edKey, TRUE);
        st->testPassed = false;
        EnableWindow(st->btnSave, FALSE);
        SetWindowTextW(st->stStatus, L"填写完整接口 URL、Key 与余额 JSONPath（如 data.balance）");
        break;
    default: // 订阅制周期重置（Claude Pro / Codex / Gemini Ultra）
        st->mode = 3; st->presetKey = L"订阅周期"; st->unit = L"次";
        SetWindowTextW(st->edName, L"Claude Pro / Codex");
        SetWindowTextW(st->lblEndpoint, L"周期上限:");
        SetWindowTextW(st->edEndpoint, L"50");
        SetWindowTextW(st->lblKey, L"套餐标签:");
        SetWindowTextW(st->edKey, L"Pro 5小时重置");
        SetWindowTextW(st->lblExtra, L"周期(小时):");
        SetWindowTextW(st->edExtra, L"5");
        EnableWindow(st->edKey, TRUE);
        st->testPassed = true;
        EnableWindow(st->btnSave, TRUE);
        SetWindowTextW(st->stStatus, L"订阅周期追踪模式（5=5小时, 24=每日, 168=每周, 720=每月），可直接保存");
        break;
    }
}

AiAccountConfig BuildAiConfigFromDlg(AiDlgState* st) {
    AiAccountConfig acc{};
    acc.id = MakeUniqueId(L"ai");
    acc.name = GetCtrlText(st->edName);
    acc.mode = st->mode;
    acc.preset = st->presetKey;
    acc.unit = st->unit;
    if (st->mode == 3) {
        acc.subLimitCount = std::max(1, _wtoi(GetCtrlText(st->edEndpoint).c_str()));
        acc.subCycleHours = std::max(1, _wtoi(GetCtrlText(st->edExtra).c_str()));
        acc.subAnchorEpoch = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        acc.subUsedCount = 0;
        const std::wstring tag = GetCtrlText(st->edKey);
        if (!tag.empty()) acc.preset = tag;
    } else {
        acc.endpointUrl = GetCtrlText(st->edEndpoint);
        if (st->mode == 1) {
            acc.remainPath = GetCtrlText(st->edExtra);
        }
    }
    return acc;
}

LRESULT CALLBACK AiDlgWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<AiDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = static_cast<AiDlgState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        if (st) st->hwnd = hwnd;
        return TRUE;
    }
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);

    switch (msg) {
    case WM_CTLCOLORSTATIC: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetBkColor(hdc, kDlgBg);
        SetTextColor(hdc, (reinterpret_cast<HWND>(lParam) == st->stStatus) ? RGB(100, 210, 255) : kSubFg);
        return reinterpret_cast<LRESULT>(st->bgBrush);
    }
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetBkColor(hdc, kCtrlBg);
        SetTextColor(hdc, kTextFg);
        return reinterpret_cast<LRESULT>(st->editBrush);
    }
    case WM_ERASEBKGND: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, st->bgBrush);
        return 1;
    }
    case WM_COMMAND: {
        const WORD id = LOWORD(wParam);
        const WORD code = HIWORD(wParam);
        if (id == 101 && code == CBN_SELCHANGE) {
            int sel = static_cast<int>(SendMessageW(st->cbPreset, CB_GETCURSEL, 0, 0));
            ApplyAiPreset(st, sel);
            return 0;
        }
        if (id == 107 && code == BN_CLICKED) {
            const bool show = (SendMessageW(st->chkShowKey, BM_GETCHECK, 0, 0) == BST_CHECKED);
            SendMessageW(st->edKey, EM_SETPASSWORDCHAR, (show || st->mode == 3) ? 0 : L'•', 0);
            InvalidateRect(st->edKey, nullptr, TRUE);
            return 0;
        }
        if (id == 201 && code == BN_CLICKED && !st->testing) {
            AiAccountConfig acc = BuildAiConfigFromDlg(st);
            std::wstring secret = (st->mode == 3) ? L"" : GetCtrlText(st->edKey);
            if (st->mode != 3 && (acc.endpointUrl.empty() || secret.empty())) {
                SetWindowTextW(st->stStatus, L"请先填写 API 地址与 API Key");
                return 0;
            }
            st->testing = true;
            EnableWindow(st->btnTest, FALSE);
            EnableWindow(st->btnSave, FALSE);
            SetWindowTextW(st->stStatus, L"正在通过 WinHTTP 异步测试拉取额度...");
            HWND targetHwnd = hwnd;
            std::thread([targetHwnd, acc, secret]() {
                auto* res = new QuotaStatus(QuotaService::TestAccount(acc, secret));
                if (!PostMessageW(targetHwnd, kMsgTestDone, 0, reinterpret_cast<LPARAM>(res))) {
                    delete res;
                }
            }).detach();
            return 0;
        }
        if (id == 202 && code == BN_CLICKED && st->testPassed && st->ctx) {
            AiAccountConfig acc = BuildAiConfigFromDlg(st);
            if (acc.name.empty()) acc.name = L"AI 账号";
            if (st->mode != 3) {
                const std::wstring secret = GetCtrlText(st->edKey);
                st->ctx->Secrets().SetSecret(acc.id, secret);
                st->ctx->Secrets().Save();
            }
            st->ctx->ConfigMgr().Config().aiAccounts.push_back(std::move(acc));
            st->ctx->ConfigMgr().Save();
            st->ctx->Quota().ReloadConfig();
            st->saved = true;
            st->closed = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == 203 && code == BN_CLICKED) {
            st->closed = true;
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    }
    case kMsgTestDone: {
        std::unique_ptr<QuotaStatus> res(reinterpret_cast<QuotaStatus*>(lParam));
        st->testing = false;
        EnableWindow(st->btnTest, TRUE);
        if (res && res->ok) {
            st->testPassed = true;
            EnableWindow(st->btnSave, TRUE);
            wchar_t okBuf[160]{};
            if (st->mode == 3) {
                swprintf_s(okBuf, L"就绪：%ls（%ls），点击「保存」生效", res->detailText.c_str(), res->resetText.c_str());
            } else {
                swprintf_s(okBuf, L"拉取成功！当前余额 %ls%.2f %ls，点击「保存」加密存储",
                           res->unit.c_str(), res->remaining, res->detailText.c_str());
            }
            SetWindowTextW(st->stStatus, okBuf);
        } else {
            st->testPassed = false;
            EnableWindow(st->btnSave, FALSE);
            std::wstring msgText = L"拉取失败：" + (res && !res->errorText.empty() ? res->errorText : L"请检查 Key 或地址");
            SetWindowTextW(st->stStatus, msgText.c_str());
        }
        return 0;
    }
    case WM_CLOSE:
        st->closed = true;
        DestroyWindow(hwnd);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void RunModalMessageLoop(HWND dlgHwnd, const bool& closedFlag) {
    MSG msg{};
    while (!closedFlag && IsWindow(dlgHwnd) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(dlgHwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
}

} // namespace

bool ShowAddMailAccountDialog(HWND owner, AppContext& ctx) {
    HINSTANCE hInst = ctx.Instance();
    constexpr wchar_t kCls[] = L"LiquidGlassAddMailDlg";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &MailDlgWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kCls;
    RegisterClassExW(&wc);

    MailDlgState st{};
    st.ctx = &ctx;
    st.bgBrush = CreateSolidBrush(kDlgBg);
    st.editBrush = CreateSolidBrush(kCtrlBg);
    st.font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                          DEFAULT_PITCH | FF_SWISS, L"Segoe UI Variable Text");

    const int W = 440, H = 356;
    const int sx = (GetSystemMetrics(SM_CXSCREEN) - W) / 2;
    const int sy = (GetSystemMetrics(SM_CYSCREEN) - H) / 2;

    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_TOPMOST,
        kCls, L"绑定邮箱（IMAPS 加密 · DPAPI 保险箱）",
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        sx, sy, W, H, owner, nullptr, hInst, &st);
    if (!dlg) {
        DeleteObject(st.bgBrush); DeleteObject(st.editBrush); DeleteObject(st.font);
        return false;
    }
    ApplyDarkTitleBar(dlg);

    auto mk = [&](const wchar_t* cls, const wchar_t* txt, DWORD style, int x, int y, int w, int h, int id) {
        HWND c = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | style, x, y, w, h, dlg,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(st.font), TRUE);
        return c;
    };

    mk(L"STATIC", L"邮箱预设:", 0, 20, 18, 76, 22, 0);
    st.cbPreset = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, 102, 14, 306, 180, 101);
    SendMessageW(st.cbPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"QQ 邮箱 (imap.qq.com:993)"));
    SendMessageW(st.cbPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"网易 163 邮箱 (imap.163.com:993)"));
    SendMessageW(st.cbPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Gmail (imap.gmail.com:993)"));
    SendMessageW(st.cbPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Outlook / Hotmail (outlook.office365.com:993)"));
    SendMessageW(st.cbPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"自定义 IMAP 服务器"));
    SendMessageW(st.cbPreset, CB_SETCURSEL, 0, 0);

    mk(L"STATIC", L"显示名称:", 0, 20, 54, 76, 22, 0);
    st.edLabel = mk(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP, 102, 50, 306, 26, 102);

    mk(L"STATIC", L"IMAP 主机:", 0, 20, 90, 76, 22, 0);
    st.edHost = mk(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP, 102, 86, 226, 26, 103);
    st.edPort = mk(L"EDIT", L"993", WS_BORDER | ES_NUMBER | WS_TABSTOP, 336, 86, 72, 26, 104);

    mk(L"STATIC", L"邮箱账号:", 0, 20, 126, 76, 22, 0);
    st.edEmail = mk(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP, 102, 122, 306, 26, 105);

    mk(L"STATIC", L"授权码:", 0, 20, 162, 76, 22, 0);
    st.edPass = mk(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | ES_PASSWORD | WS_TABSTOP, 102, 158, 240, 26, 106);
    st.chkShowPass = mk(L"BUTTON", L"显示", BS_AUTOCHECKBOX | WS_TABSTOP, 350, 160, 58, 22, 107);

    st.stStatus = mk(L"STATIC", L"", 0, 20, 200, 388, 44, 108);

    st.btnTest = mk(L"BUTTON", L"测试连接", BS_PUSHBUTTON | WS_TABSTOP, 20, 264, 108, 32, 201);
    st.btnSave = mk(L"BUTTON", L"保存绑定", BS_DEFPUSHBUTTON | WS_TABSTOP, 212, 264, 94, 32, 202);
    st.btnCancel = mk(L"BUTTON", L"取消", BS_PUSHBUTTON | WS_TABSTOP, 314, 264, 94, 32, 203);

    ApplyMailPreset(&st, 0);
    SetForegroundWindow(dlg);
    SetFocus(st.edEmail);

    RunModalMessageLoop(dlg, st.closed);

    DeleteObject(st.bgBrush);
    DeleteObject(st.editBrush);
    DeleteObject(st.font);
    return st.saved;
}

bool ShowAddAiAccountDialog(HWND owner, AppContext& ctx) {
    HINSTANCE hInst = ctx.Instance();
    constexpr wchar_t kCls[] = L"LiquidGlassAddAiDlg";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &AiDlgWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kCls;
    RegisterClassExW(&wc);

    AiDlgState st{};
    st.ctx = &ctx;
    st.bgBrush = CreateSolidBrush(kDlgBg);
    st.editBrush = CreateSolidBrush(kCtrlBg);
    st.font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                          DEFAULT_PITCH | FF_SWISS, L"Segoe UI Variable Text");

    const int W = 450, H = 356;
    const int sx = (GetSystemMetrics(SM_CXSCREEN) - W) / 2;
    const int sy = (GetSystemMetrics(SM_CYSCREEN) - H) / 2;

    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME | WS_EX_TOPMOST,
        kCls, L"添加 AI 账号（余额拉取 / 订阅周期 · DPAPI 加密）",
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        sx, sy, W, H, owner, nullptr, hInst, &st);
    if (!dlg) {
        DeleteObject(st.bgBrush); DeleteObject(st.editBrush); DeleteObject(st.font);
        return false;
    }
    ApplyDarkTitleBar(dlg);

    auto mk = [&](const wchar_t* cls, const wchar_t* txt, DWORD style, int x, int y, int w, int h, int id) {
        HWND c = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | style, x, y, w, h, dlg,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(st.font), TRUE);
        return c;
    };

    mk(L"STATIC", L"平台预设:", 0, 20, 18, 78, 22, 0);
    st.cbPreset = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, 104, 14, 314, 200, 101);
    SendMessageW(st.cbPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"DeepSeek 官方余额 (api.deepseek.com)"));
    SendMessageW(st.cbPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"OpenRouter 余额 (openrouter.ai)"));
    SendMessageW(st.cbPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"硅基流动 SiliconFlow (api.siliconflow.cn)"));
    SendMessageW(st.cbPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"OneAPI / NewAPI 中转站"));
    SendMessageW(st.cbPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"自定义 HTTP + JSONPath 提取"));
    SendMessageW(st.cbPreset, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"订阅制周期重置追踪 (5h / 日 / 周 / 月)"));
    SendMessageW(st.cbPreset, CB_SETCURSEL, 0, 0);

    mk(L"STATIC", L"账号名称:", 0, 20, 54, 78, 22, 0);
    st.edName = mk(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP, 104, 50, 314, 26, 102);

    st.lblEndpoint = mk(L"STATIC", L"API 地址:", 0, 20, 90, 78, 22, 0);
    st.edEndpoint = mk(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP, 104, 86, 314, 26, 103);

    st.lblKey = mk(L"STATIC", L"API Key:", 0, 20, 126, 78, 22, 0);
    st.edKey = mk(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | ES_PASSWORD | WS_TABSTOP, 104, 122, 248, 26, 105);
    st.chkShowKey = mk(L"BUTTON", L"显示", BS_AUTOCHECKBOX | WS_TABSTOP, 360, 124, 58, 22, 107);

    st.lblExtra = mk(L"STATIC", L"备注/路径:", 0, 20, 162, 78, 22, 0);
    st.edExtra = mk(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP, 104, 158, 314, 26, 106);

    st.stStatus = mk(L"STATIC", L"", 0, 20, 200, 398, 44, 108);

    st.btnTest = mk(L"BUTTON", L"测试拉取", BS_PUSHBUTTON | WS_TABSTOP, 20, 264, 108, 32, 201);
    st.btnSave = mk(L"BUTTON", L"保存账号", BS_DEFPUSHBUTTON | WS_TABSTOP, 222, 264, 94, 32, 202);
    st.btnCancel = mk(L"BUTTON", L"取消", BS_PUSHBUTTON | WS_TABSTOP, 324, 264, 94, 32, 203);

    ApplyAiPreset(&st, 0);
    SetForegroundWindow(dlg);
    SetFocus(st.edKey);

    RunModalMessageLoop(dlg, st.closed);

    DeleteObject(st.bgBrush);
    DeleteObject(st.editBrush);
    DeleteObject(st.font);
    return st.saved;
}

} // namespace lg
