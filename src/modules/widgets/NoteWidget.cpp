#include "modules/widgets/NoteWidget.h"
#include "core/AppContext.h"
#include "core/ConfigManager.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace lg {

namespace {

bool PtInR(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

struct NoteDialogState {
    std::wstring text;
    bool accepted = false;
    bool done = false;
    HWND editHwnd = nullptr;
    HFONT font = nullptr;
    float dpiScale = 1.0f;
};

LRESULT CALLBACK NoteEditDlgProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<NoteDialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = static_cast<NoteDialogState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        if (st) {
            auto S = [&](int d) { return static_cast<int>(std::lround(d * st->dpiScale)); };
            st->font = CreateFontW(-S(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
            st->editHwnd = CreateWindowExW(
                WS_EX_CLIENTEDGE, L"EDIT", st->text.c_str(),
                WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN,
                S(14), S(14), S(372), S(176), hwnd, reinterpret_cast<HMENU>(101), cs->hInstance, nullptr);
            HWND hOk = CreateWindowExW(
                0, L"BUTTON", L"保存便签",
                WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                S(222), S(202), S(82), S(30), hwnd, reinterpret_cast<HMENU>(IDOK), cs->hInstance, nullptr);
            HWND hCancel = CreateWindowExW(
                0, L"BUTTON", L"取消",
                WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                S(312), S(202), S(74), S(30), hwnd, reinterpret_cast<HMENU>(IDCANCEL), cs->hInstance, nullptr);
            if (st->font) {
                SendMessageW(st->editHwnd, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
                SendMessageW(hOk, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
                SendMessageW(hCancel, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
            }
            SetFocus(st->editHwnd);
        }
        return 0;
    }
    case WM_COMMAND:
        if (!st) break;
        if (LOWORD(wParam) == IDOK) {
            if (st->editHwnd) {
                const int len = GetWindowTextLengthW(st->editHwnd);
                std::wstring buf(static_cast<size_t>(std::max(0, len)) + 1, L'\0');
                GetWindowTextW(st->editHwnd, buf.data(), static_cast<int>(buf.size()));
                buf.resize(wcslen(buf.c_str()));
                st->text = std::move(buf);
            }
            st->accepted = true;
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if (LOWORD(wParam) == IDCANCEL) {
            st->accepted = false;
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    case WM_CLOSE:
        if (st) { st->accepted = false; st->done = true; }
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        if (st && st->font) { DeleteObject(st->font); st->font = nullptr; }
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool ShowNoteEditDialog(HINSTANCE hInst, HWND owner, std::wstring& inOutText) {
    static constexpr wchar_t kCls[] = L"VellumNoteEditDlg";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &NoteEditDlgProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = kCls;
    RegisterClassExW(&wc);

    const UINT dpi = owner ? GetDpiForWindow(owner) : GetDpiForSystem();
    const float dpiScale = static_cast<float>(dpi) / 96.0f;
    NoteDialogState st{};
    st.text = inOutText;
    st.dpiScale = dpiScale;

    RECT rc{ 0, 0, static_cast<LONG>(std::lround(400.0f * dpiScale)), static_cast<LONG>(std::lround(244.0f * dpiScale)) };
    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    const DWORD exStyle = WS_EX_DLGMODALFRAME | WS_EX_TOPMOST;
    AdjustWindowRectExForDpi(&rc, style, FALSE, exStyle, dpi);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    HMONITOR hm = owner ? MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST) : MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{}; mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hm, &mi);
    const int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - w) / 2;
    const int y = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - h) / 2;

    HWND dlg = CreateWindowExW(exStyle, kCls, L"编辑桌面便签", style, x, y, w, h, owner, nullptr, hInst, &st);
    if (!dlg) return false;
    ShowWindow(dlg, SW_SHOW);
    SetForegroundWindow(dlg);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
            SendMessageW(dlg, WM_COMMAND, IDCANCEL, 0);
            continue;
        }
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (st.accepted) {
        inOutText = std::move(st.text);
        return true;
    }
    return false;
}

} // namespace

NoteWidget::NoteWidget()
    : WidgetBase(316.0f, 152.0f, 24.0f) {}

NoteWidget::~NoteWidget() {
    Destroy();
}

bool NoteWidget::OnCreateContent() {
    if (!Context()) return false;
    IDWriteFactory* dw = Context()->Graphics().DWriteFactory();
    if (!dw) return false;

    auto makeFmt = [&](float sz, DWRITE_FONT_WEIGHT w, DWRITE_TEXT_ALIGNMENT align, bool wrap,
                       Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) -> bool {
        if (FAILED(dw->CreateTextFormat(L"Microsoft YaHei UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                        DWRITE_FONT_STRETCH_NORMAL, sz, L"zh-CN", &out))) {
            return false;
        }
        out->SetTextAlignment(align);
        out->SetParagraphAlignment(wrap ? DWRITE_PARAGRAPH_ALIGNMENT_NEAR : DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        out->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
        return true;
    };
    if (!makeFmt(12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, false, m_hdrFmt) ||
        !makeFmt(12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true, m_bodyFmt) ||
        !makeFmt(10.5f, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, false, m_btnFmt)) {
        return false;
    }
    m_noteText = Context()->ConfigMgr().Config().noteText;
    if (m_noteText.empty()) {
        m_noteText = L"点击右上角「编辑」记录今日待办，或启动 25 分钟专注番茄钟。";
    }
    return true;
}

void NoteWidget::OnDestroyContent() {
    if (OverlayHwnd()) {
        KillTimer(OverlayHwnd(), kTimerIdPomodoro);
    }
    m_btnFmt.Reset();
    m_bodyFmt.Reset();
    m_hdrFmt.Reset();
}

D2D1_RECT_F NoteWidget::GetEditBtnRect() const {
    return D2D1::RectF(WidthDip() - 52.0f, 12.0f, WidthDip() - 14.0f, 34.0f);
}

D2D1_RECT_F NoteWidget::GetResetBtnRect() const {
    return D2D1::RectF(WidthDip() - 94.0f, 12.0f, WidthDip() - 56.0f, 34.0f);
}

D2D1_RECT_F NoteWidget::GetPomoBtnRect() const {
    return D2D1::RectF(WidthDip() - 166.0f, 12.0f, WidthDip() - 98.0f, 34.0f);
}

void NoteWidget::TogglePomodoro() {
    if (m_pomoFinished) {
        m_pomoRemainingSec = kDefaultPomodoroSec;
        m_pomoFinished = false;
    }
    m_pomoRunning = !m_pomoRunning;
    if (OverlayHwnd()) {
        if (m_pomoRunning) {
            SetTimer(OverlayHwnd(), kTimerIdPomodoro, 1000, nullptr);
        } else {
            KillTimer(OverlayHwnd(), kTimerIdPomodoro);
        }
    }
    RenderNow();
}

void NoteWidget::ResetPomodoro() {
    m_pomoRunning = false;
    m_pomoFinished = false;
    m_pomoRemainingSec = kDefaultPomodoroSec;
    if (OverlayHwnd()) {
        KillTimer(OverlayHwnd(), kTimerIdPomodoro);
    }
    RenderNow();
}

void NoteWidget::PromptEditNote() {
    if (!Context()) return;
    std::wstring txt = m_noteText;
    if (ShowNoteEditDialog(Context()->Instance(), OverlayHwnd(), txt)) {
        m_noteText = txt;
        Context()->ConfigMgr().Config().noteText = m_noteText;
        Context()->ConfigMgr().Save();
        RenderNow();
    }
}

void NoteWidget::OnWidgetTimer(UINT_PTR timerId) {
    if (timerId == kTimerIdPomodoro && m_pomoRunning) {
        if (m_pomoRemainingSec > 0) {
            --m_pomoRemainingSec;
        }
        if (m_pomoRemainingSec <= 0) {
            m_pomoRunning = false;
            m_pomoFinished = true;
            if (OverlayHwnd()) KillTimer(OverlayHwnd(), kTimerIdPomodoro);
            MessageBeep(MB_OK);
        }
        RenderNow();
    }
}

void NoteWidget::OnAppendContextMenu(HMENU hMenu) {
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, kMenuIdEditNote, L"编辑便签内容...");
    AppendMenuW(hMenu, MF_STRING, kMenuIdTogglePomo, m_pomoRunning ? L"暂停番茄钟" : L"开始 25 分钟番茄钟");
    AppendMenuW(hMenu, MF_STRING, kMenuIdResetPomo, L"重置番茄钟");
}

bool NoteWidget::OnContextMenuCommand(UINT cmd) {
    if (cmd == kMenuIdEditNote) { PromptEditNote(); return true; }
    if (cmd == kMenuIdTogglePomo) { TogglePomodoro(); return true; }
    if (cmd == kMenuIdResetPomo) { ResetPomodoro(); return true; }
    return false;
}

bool NoteWidget::OnPointerDown(float dipX, float dipY) {
    if (PtInR(GetPomoBtnRect(), dipX, dipY)) { m_pressedBtn = 1; RenderNow(); return true; }
    if (PtInR(GetResetBtnRect(), dipX, dipY)) { m_pressedBtn = 2; RenderNow(); return true; }
    if (PtInR(GetEditBtnRect(), dipX, dipY)) { m_pressedBtn = 3; RenderNow(); return true; }
    return false;
}

void NoteWidget::OnPointerMove(float dipX, float dipY) {
    int h = 0;
    if (PtInR(GetPomoBtnRect(), dipX, dipY)) h = 1;
    else if (PtInR(GetResetBtnRect(), dipX, dipY)) h = 2;
    else if (PtInR(GetEditBtnRect(), dipX, dipY)) h = 3;
    if (h != m_hoverBtn) {
        m_hoverBtn = h;
        RenderNow();
    }
}

void NoteWidget::OnPointerLeave() {
    if (m_hoverBtn != 0 || m_pressedBtn != 0) {
        m_hoverBtn = 0;
        m_pressedBtn = 0;
        RenderNow();
    }
}

void NoteWidget::OnPointerUp(float dipX, float dipY) {
    const int p = m_pressedBtn;
    m_pressedBtn = 0;
    if (p == 1 && PtInR(GetPomoBtnRect(), dipX, dipY)) TogglePomodoro();
    else if (p == 2 && PtInR(GetResetBtnRect(), dipX, dipY)) ResetPomodoro();
    else if (p == 3 && PtInR(GetEditBtnRect(), dipX, dipY)) PromptEditNote();
    else if (p != 0) RenderNow();
}

void NoteWidget::OnDrawContent(ID2D1DeviceContext* dc, float widthDip, float heightDip, bool useDarkInk) {
    using Microsoft::WRL::ComPtr;
    if (!dc || !Context()) return;
    const ThemePalette pal = Context()->CurrentThemePalette();

    ComPtr<ID2D1SolidColorBrush> priBr, secBr, accBr, pillBg, hovBg, divBr;
    if (useDarkInk) {
        dc->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.11f, 0.19f, 0.92f), &priBr);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.12f, 0.20f, 0.32f, 0.72f), &secBr);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.34f), &pillBg);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.52f), &hovBg);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.10f), &divBr);
    } else {
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f), &priBr);
        dc->CreateSolidColorBrush(D2D1::ColorF(0.90f, 0.94f, 1.0f, 0.78f), &secBr);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f), &pillBg);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f), &hovBg);
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), &divBr);
    }
    dc->CreateSolidColorBrush(
        m_pomoFinished ? D2D1::ColorF(0.22f, 0.84f, 0.48f, 0.95f) : pal.accent, &accBr);

    // 标题 + 番茄钟状态按钮 + 重置 + 编辑
    if (m_hdrFmt && priBr) {
        dc->DrawTextW(L"便签", 2, m_hdrFmt.Get(), D2D1::RectF(16.0f, 12.0f, 130.0f, 34.0f), priBr.Get());
    }

    auto drawChip = [&](const D2D1_RECT_F& r, int id, const std::wstring& txt, bool highlight) {
        ID2D1Brush* bg = highlight ? accBr.Get() : ((m_hoverBtn == id) ? hovBg.Get() : pillBg.Get());
        if (bg) dc->FillRoundedRectangle(D2D1::RoundedRect(r, 9.0f, 9.0f), bg);
        if (m_btnFmt && priBr) {
            ComPtr<ID2D1SolidColorBrush> onAcc;
            if (highlight) dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f), &onAcc);
            dc->DrawTextW(txt.c_str(), static_cast<UINT32>(txt.size()), m_btnFmt.Get(), r,
                          (highlight && onAcc) ? onAcc.Get() : priBr.Get());
        }
    };

    wchar_t pomoBuf[24]{};
    swprintf_s(pomoBuf, L"%s %02d:%02d", m_pomoRunning ? L"⏸" : L"▶", m_pomoRemainingSec / 60, m_pomoRemainingSec % 60);
    drawChip(GetPomoBtnRect(), 1, pomoBuf, m_pomoRunning || m_pomoFinished);
    drawChip(GetResetBtnRect(), 2, L"重置", false);
    drawChip(GetEditBtnRect(), 3, L"编辑", false);

    if (divBr) {
        dc->DrawLine(D2D1::Point2F(16.0f, 41.0f), D2D1::Point2F(widthDip - 16.0f, 41.0f), divBr.Get(), 0.75f);
    }

    // 便签正文区
    if (m_bodyFmt && secBr) {
        const D2D1_RECT_F bodyR = D2D1::RectF(16.0f, 48.0f, widthDip - 16.0f, heightDip - 14.0f);
        dc->DrawTextW(m_noteText.c_str(), static_cast<UINT32>(m_noteText.size()), m_bodyFmt.Get(), bodyR, priBr ? priBr.Get() : secBr.Get());
    }
}

} // namespace lg
