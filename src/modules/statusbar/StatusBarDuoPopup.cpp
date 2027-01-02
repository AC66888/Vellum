#include "modules/statusbar/StatusBarInternal.h"

namespace lg {
using namespace statusbar_internal;

// ===== 中岛命中窗口的消息处理 =====
LRESULT CALLBACK StatusBarModule::DuoHitWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    StatusBarModule* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<StatusBarModule*>(cs->lpCreateParams);
        if (self) {
            self->m_duoHitHwnd = hwnd;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<StatusBarModule*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (!self) {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    if (msg == WM_ACTIVATE) {
        if (LOWORD(wParam) == WA_INACTIVE && self->m_duoTargetExpanded &&
            !self->IsAnyDuoFlyoutOpen() && self->m_duoPopupDragSlider == 0) {
            self->StartDuoAnimation(false);
        }
        return 0;
    }
    if (msg == WM_MOUSEMOVE) {
        // 中途打断支持：收起动画进行中鼠标再次移入中岛，立刻从当前进度平滑反向展开（550ms）
        if (!self->m_duoTargetExpanded && self->m_duoAnimating && self->m_duoMorphP < 0.98f) {
            self->StartDuoAnimation(true);
            return 0;
        }
        if (self->m_duoTargetExpanded) {
            if (!self->m_trackingLeave) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                TrackMouseEvent(&tme);
                self->m_trackingLeave = true;
            }
            self->m_duoLeaveAt = 0;
            const float duoW = self->m_duoPillLocal.right - self->m_duoPillLocal.left;
            const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / self->m_dpiScale;
            int slot = -1;
            if (xDip >= 14.0f && xDip <= duoW - 14.0f) {
                const float slotW = std::max(1.0f, (duoW - 36.0f) / 6.0f);
                slot = std::clamp(static_cast<int>((xDip - 18.0f) / slotW), 0, 5);
            }
            if (slot != self->m_duoHoverSlot) {
                self->m_duoHoverSlot = slot;
                self->m_barDirty = true;
                if (self->m_ctx) {
                    self->m_ctx->RequestFrame();
                }
            }
        }
        return 0;
    }
    if (msg == WM_MOUSELEAVE) {
        self->m_trackingLeave = false;
        if (self->m_duoHoverSlot != -1) {
            self->m_duoHoverSlot = -1;
            self->m_barDirty = true;
            if (self->m_ctx) {
                self->m_ctx->RequestFrame();
            }
        }
        // 自动收起统一由 kTimerDuoHoverGuard (50ms) 按联合热区 UnionRect 判定，不在离开命中窗瞬间误收
        if (self->m_duoTargetExpanded && self->m_glassBgHwnd) {
            SetTimer(self->m_glassBgHwnd, kTimerDuoHoverGuard, 50, nullptr);
        }
        return 0;
    }
    if (msg == WM_MOUSEWHEEL) {
        if (self->m_duoTargetExpanded && self->m_ctx) {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            // 悬停亮度槽位（槽位 2）：滚轮实时调节屏幕亮度
            if (self->m_duoHoverSlot == 2) {
                const int step = (delta > 0) ? 5 : -5;
                self->m_ctx->Brightness().SetBrightnessAsync(std::clamp(self->m_ctx->Brightness().BrightnessPercent() + step, 0, 100));
                if (self->m_duoPopupHwnd && self->m_duoPopupMode == 1) {
                    self->RenderDuoQuickPopup();
                }
                return 0;
            }
            // 悬停音量槽位（槽位 3）：滚轮实时调节系统音量
            if (self->m_duoHoverSlot == 3) {
                const float step = (delta > 0) ? 0.04f : -0.04f;
                auto& audio = self->m_ctx->Audio();
                audio.SyncFromEndpoint();
                if (audio.IsMuted() && step > 0.0f) {
                    audio.ToggleMute();
                }
                audio.SetVolume(std::clamp(audio.Volume() + step, 0.0f, 1.0f));
                self->m_barDirty = true;
                self->RenderBarFrame();
                if (self->m_duoPopupHwnd && self->m_duoPopupMode == 1) {
                    self->RenderDuoQuickPopup();
                }
                return 0;
            }
        }
    }
    if (msg == WM_LBUTTONDOWN) {
        const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / self->m_dpiScale;
        ClickAuditLog::Instance().Log("DUO", "LBUTTONDOWN xDip=%.1f expanded=%d morphP=%.2f duoW=%.1f",
            xDip, self->m_duoTargetExpanded ? 1 : 0, self->m_duoMorphP,
            self->m_duoPillLocal.right - self->m_duoPillLocal.left);
        self->HandleDuoSlotClick(xDip);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ============================================================================
// 中岛就地交互：系统输入法切换 + 轻巧液态玻璃音量/电池快捷浮层（绝不跳设置）
// ============================================================================

void StatusBarModule::RegisterAppBar() {
    // 不再注册 SHAppBarMessage，也不在 OnDisplayChanged/SPI_SETWORKAREA 回调链中反向修改工作区（防止消息风暴死循环）
    m_appBarRegistered = false;
}

void StatusBarModule::UnregisterAppBar() {
    m_appBarRegistered = false;
}

bool StatusBarModule::IsAnyDuoFlyoutOpen() const {
    if (m_duoPopupHwnd && IsWindowVisible(m_duoPopupHwnd)) {
        return true;
    }
    HWND ov1 = FindWindowW(L"NotifyIconOverflowWindow", nullptr);
    HWND ov2 = FindWindowW(L"TopLevelWindowForOverflowXamlIsland", nullptr);
    return (ov1 && IsWindowVisible(ov1)) || (ov2 && IsWindowVisible(ov2));
}

bool StatusBarModule::IsPointInDuoUnionRect(POINT pt) const {
    const LONG marginPx = static_cast<LONG>(std::lround(12.0f * m_dpiScale));
    RECT unionRc{};
    bool hasAny = false;
    if (m_duoHitHwnd && GetWindowRect(m_duoHitHwnd, &unionRc)) {
        hasAny = true;
    }
    if (m_duoPopupHwnd && IsWindowVisible(m_duoPopupHwnd)) {
        RECT popRc{};
        if (GetWindowRect(m_duoPopupHwnd, &popRc)) {
            if (hasAny) {
                RECT combined{};
                UnionRect(&combined, &unionRc, &popRc);
                unionRc = combined;
            } else {
                unionRc = popRc;
                hasAny = true;
            }
        }
    }
    if (!hasAny) {
        return false;
    }
    InflateRect(&unionRc, marginPx, marginPx);
    return PtInRect(&unionRc, pt) != FALSE;
}

void StatusBarModule::HandleDuoSlotClick(float localXDip) {
    if (!m_duoTargetExpanded) {
        StartDuoAnimation(true);
        return;
    }
    const float duoW = m_duoPillLocal.right - m_duoPillLocal.left;
    if (localXDip < 12.0f || localXDip > duoW - 12.0f) {
        StartDuoAnimation(false);
        return;
    }
    const float slotW = std::max(1.0f, (duoW - 36.0f) / 6.0f);
    const int slot = std::clamp(static_cast<int>((localXDip - 18.0f) / slotW), 0, 5);
    ClickAuditLog::Instance().Log("DUO", "HandleDuoSlotClick slot=%d xDip=%.1f duoW=%.1f", slot, localXDip, duoW);
    switch (slot) {
    case 0:
        ShowNativeTrayOverflow();
        break;
    case 1:
        HideDuoQuickPopup();
        SwitchSystemInputMethod();
        break;
    case 2: // ☀️ 屏幕亮度
    case 3: // 🔊 系统音量（点击亮度或音量均弹出统一的液态玻璃亮度+音量控制浮层）
        if (m_duoPopupHwnd && m_duoPopupMode == 1) {
            HideDuoQuickPopup();
        } else if (GetTickCount64() - m_lastPopupCloseMs >= 180) {
            ShowDuoQuickPopup(1);
        }
        break;
    case 4:
        HideDuoQuickPopup();
        if (m_ctx) {
            m_ctx->ToggleControlCenter();
        }
        break;
    case 5:
        if (m_duoPopupHwnd && m_duoPopupMode == 2) {
            HideDuoQuickPopup();
        } else if (GetTickCount64() - m_lastPopupCloseMs >= 180) {
            ShowDuoQuickPopup(2);
        }
        break;
    default:
        StartDuoAnimation(false);
        break;
    }
}

void StatusBarModule::SyncRealImeState() {
    HWND fg = GetForegroundWindow();
    if (!fg || !IsWindow(fg)) return;
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(fg, &pid);
    if (tid == 0) return;

    const HKL hkl = GetKeyboardLayout(tid);
    const WORD langId = PRIMARYLANGID(LOWORD(reinterpret_cast<uintptr_t>(hkl)));
    if (langId != LANG_CHINESE) {
        m_imeChinese = false;
        return;
    }

    HWND imeWnd = ImmGetDefaultIMEWnd(fg);
    if (imeWnd && IsWindow(imeWnd)) {
        DWORD_PTR openStatus = 0;
        DWORD_PTR convMode = 0;
        const bool okOpen = SendMessageTimeoutW(
            imeWnd, WM_IME_CONTROL, 0x0005 /*IMC_GETOPENSTATUS*/, 0,
            SMTO_ABORTIFHUNG | SMTO_BLOCK, 30, &openStatus) != 0;
        const bool okConv = SendMessageTimeoutW(
            imeWnd, WM_IME_CONTROL, 0x0001 /*IMC_GETCONVERSIONMODE*/, 0,
            SMTO_ABORTIFHUNG | SMTO_BLOCK, 30, &convMode) != 0;
        if (okOpen && openStatus == 0) {
            m_imeChinese = false;
            return;
        }
        if (okConv) {
            m_imeChinese = (convMode & IME_CMODE_NATIVE) != 0;
            return;
        }
    }
    m_imeChinese = true;
}

void StatusBarModule::UpdateAutoHideState() {
    if (!m_ctx || !m_enabled || !m_barMode || m_fullscreenHidden || !m_glassBgHwnd) return;
    const int mode = m_ctx->ConfigMgr().Config().statusBarAutoHide;
    if (mode <= 0) {
        if (m_autoHideHidden) {
            m_autoHideHidden = false;
            ShowWindow(m_glassBgHwnd, SW_SHOWNOACTIVATE);
            if (m_barHitHwnd) ShowWindow(m_barHitHwnd, SW_SHOWNOACTIVATE);
            if (m_duoHitHwnd) ShowWindow(m_duoHitHwnd, SW_SHOWNOACTIVATE);
        }
        return;
    }

    // 浮窗或预览打开期间绝不自动隐藏
    if (m_duoPopupHwnd || m_duoTargetExpanded || m_isDraggingBarItem ||
        (m_ctx->Preview().IsVisible() && m_ctx->Preview().CurrentOwner() == this)) {
        if (m_autoHideHidden) {
            m_autoHideHidden = false;
            ShowWindow(m_glassBgHwnd, SW_SHOWNOACTIVATE);
            if (m_barHitHwnd) ShowWindow(m_barHitHwnd, SW_SHOWNOACTIVATE);
            if (m_duoHitHwnd) ShowWindow(m_duoHitHwnd, SW_SHOWNOACTIVATE);
        }
        m_autoHideLeaveMs = 0;
        return;
    }

    POINT pt{};
    GetCursorPos(&pt);
    const bool atBottomEdge = (pt.x >= m_monitorRect.left && pt.x <= m_monitorRect.right &&
                               pt.y >= m_monitorRect.bottom - 4 && pt.y <= m_monitorRect.bottom);
    const bool overBar = (!m_autoHideHidden &&
                          pt.x >= m_glassScreenRect.left && pt.x <= m_glassScreenRect.right &&
                          pt.y >= m_glassScreenRect.top - 6 && pt.y <= m_monitorRect.bottom);

    bool shouldHide = (mode == 1);
    if (mode == 2) {
        // 智能避让：仅当前台普通窗口覆盖主屏底部任务栏高度区域时自动隐藏
        shouldHide = false;
        HWND fg = GetForegroundWindow();
        auto isShellOrOwn = [](HWND h) -> bool {
            if (!h) return true;
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (pid == GetCurrentProcessId()) return true;
            wchar_t cls[64]{};
            GetClassNameW(h, cls, ARRAYSIZE(cls));
            return wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 ||
                   wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
                   wcscmp(cls, L"NotifyIconOverflowWindow") == 0 ||
                   wcscmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0;
        };
        if (fg && !isShellOrOwn(fg)) {
            RECT fr{};
            if (GetWindowRect(fg, &fr)) {
                const bool onPrimary = (fr.left < m_monitorRect.right && fr.right > m_monitorRect.left);
                if (onPrimary && (IsZoomed(fg) || fr.bottom > m_glassScreenRect.top)) {
                    shouldHide = true;
                }
            }
        }
    }

    if (atBottomEdge || overBar || !shouldHide) {
        m_autoHideLeaveMs = 0;
        if (m_autoHideHidden) {
            m_autoHideHidden = false;
            ShowWindow(m_glassBgHwnd, SW_SHOWNOACTIVATE);
            if (m_barHitHwnd) ShowWindow(m_barHitHwnd, SW_SHOWNOACTIVATE);
            if (m_duoHitHwnd) ShowWindow(m_duoHitHwnd, SW_SHOWNOACTIVATE);
        }
        return;
    }

    const ULONGLONG now = GetTickCount64();
    if (m_autoHideLeaveMs == 0) {
        m_autoHideLeaveMs = now;
    } else if (!m_autoHideHidden && (now - m_autoHideLeaveMs) >= 420) {
        m_autoHideHidden = true;
        ShowWindow(m_glassBgHwnd, SW_HIDE);
        if (m_barHitHwnd) ShowWindow(m_barHitHwnd, SW_HIDE);
        if (m_duoHitHwnd) ShowWindow(m_duoHitHwnd, SW_HIDE);
    }
}

void StatusBarModule::SwitchSystemInputMethod() {
    // 若系统安装了多种键盘布局（例如 中文 + 美式英文），用 Win + Space 在布局间切换；
    // 若仅安装了单一中文输入法（如微软拼音/搜狗/微信输入法），单按一次左 Shift 是全系统通用的中/英文模式切换热键！
    const int layoutCount = GetKeyboardLayoutList(0, nullptr);
    if (layoutCount > 1) {
        INPUT inputs[4]{};
        inputs[0].type = INPUT_KEYBOARD; inputs[0].ki.wVk = VK_LWIN;
        inputs[1].type = INPUT_KEYBOARD; inputs[1].ki.wVk = VK_SPACE;
        inputs[2].type = INPUT_KEYBOARD; inputs[2].ki.wVk = VK_SPACE; inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
        inputs[3].type = INPUT_KEYBOARD; inputs[3].ki.wVk = VK_LWIN; inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(4, inputs, sizeof(INPUT));
    } else {
        INPUT inputs[2]{};
        inputs[0].type = INPUT_KEYBOARD; inputs[0].ki.wVk = VK_LSHIFT;
        inputs[1].type = INPUT_KEYBOARD; inputs[1].ki.wVk = VK_LSHIFT; inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, inputs, sizeof(INPUT));
    }

    m_imeChinese = !m_imeChinese;
    m_barDirty = true;
    if (m_ctx) {
        m_ctx->RequestFrame();
    }
}

void StatusBarModule::HideDuoQuickPopup() {
    if (m_popupMouseHook) {
        UnhookWindowsHookEx(m_popupMouseHook);
        m_popupMouseHook = nullptr;
    }
    if (g_activePopupHookOwner == this) {
        g_activePopupHookOwner = nullptr;
        g_activePopupHwnd = nullptr;
        g_activePopupGlassHwnd = nullptr;
    }
    if (m_duoPopupHwnd) {
        m_lastPopupCloseMs = GetTickCount64();
    }
    m_duoPopupDragSlider = 0;
    m_duoPopupMode = 0;
    for (auto& e : m_trayOverflowItems) {
        e.icon.Reset();
    }
    if (m_popupD2d) {
        m_popupD2d->SetTarget(nullptr);
    }
    m_popupTargetBmp.Reset();
    m_popupDcompVisual.Reset();
    m_popupDcompTarget.Reset();
    m_popupSwapChain.Reset();
    m_popupD2d.Reset();
    if (m_duoPopupHwnd) {
        DestroyWindow(m_duoPopupHwnd);
        m_duoPopupHwnd = nullptr;
    }
    m_duoPopupW = 0;
    m_duoPopupH = 0;
    if (m_ctx) {
        m_ctx->TrimProcessMemory();
    }
}

void StatusBarModule::ShowDuoQuickPopup(int mode) {
    ClickAuditLog::Instance().Log("DUO", "ShowDuoQuickPopup mode=%d items=%zu inFlight=%d",
        mode, m_trayOverflowItems.size(), (m_trayOverflowScanInFlight && m_trayOverflowScanInFlight->load()) ? 1 : 0);
    if (!m_ctx || !m_glassBgHwnd || (mode != 1 && mode != 2 && mode != 3 && mode != 4)) {
        return;
    }
    m_ctx->NotifyTransientPopupOpened(this);
    HidePreviewWindow();
    HideDuoQuickPopup();
    m_duoPopupMode = mode;
    m_trayOverflowHover = -1;
    if (mode == 1) {
        m_ctx->Audio().SyncFromEndpoint();
    } else if (mode == 4) {
        SYSTEMTIME lt{};
        GetLocalTime(&lt);
        m_calYear = static_cast<int>(lt.wYear);
        m_calMonth = static_cast<int>(lt.wMonth);
    }

    constexpr size_t kTrayGridCols = 5;
    constexpr float kTrayCellDip = 40.0f;
    const size_t trayRows = (mode == 3) ? std::max<size_t>(1, (m_trayOverflowItems.size() + kTrayGridCols - 1) / kTrayGridCols) : 1;
    const float popWDip = (mode == 1) ? 256.0f
        : ((mode == 2) ? 244.0f
            : ((mode == 4) ? 276.0f : (24.0f + static_cast<float>(kTrayGridCols) * kTrayCellDip)));
    const float popHDip = (mode == 1) ? 104.0f
        : ((mode == 2) ? 94.0f
            : ((mode == 4) ? 292.0f : (36.0f + static_cast<float>(trayRows) * kTrayCellDip + 10.0f)));
    m_duoPopupW = std::max(1, static_cast<int>(std::lround(popWDip * m_dpiScale)));
    m_duoPopupH = std::max(1, static_cast<int>(std::lround(popHDip * m_dpiScale)));

    float anchorCxDip = (m_duoPillLocal.left + m_duoPillLocal.right) * 0.5f;
    if (mode == 3) {
        // 托盘浮窗严格锚定在 ^ 按钮（槽位 0）正上方
        const float duoW = m_duoPillLocal.right - m_duoPillLocal.left;
        const float slotW = (duoW - 36.0f) / 6.0f;
        anchorCxDip = m_duoPillLocal.left + 18.0f + slotW * 0.5f;
    } else if (mode == 4) {
        // 月历浮窗锚定在右侧时钟胶囊上方
        anchorCxDip = (m_clockPillLocal.left + m_clockPillLocal.right) * 0.5f;
    }
    int px = m_bgWinX + static_cast<int>(std::lround(anchorCxDip * m_dpiScale)) - m_duoPopupW / 2;
    int py = m_bgWinY + static_cast<int>(std::lround((m_duoPillLocal.top - 10.0f) * m_dpiScale)) - m_duoPopupH;
    const int monL = m_monitorRect.left + static_cast<int>(std::lround(12.0f * m_dpiScale));
    const int monR = m_monitorRect.right - static_cast<int>(std::lround(12.0f * m_dpiScale));
    if (monR > monL + m_duoPopupW) {
        px = std::clamp(px, monL, monR - m_duoPopupW);
    }
    py = std::max(static_cast<int>(m_monitorRect.top + 8), py);

    HINSTANCE hInst = m_ctx->Instance();
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &StatusBarModule::DuoPopupWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"LiquidGlassDuoQuickPopup";
    RegisterClassExW(&wc);

    // 关键：加 WS_EX_NOACTIVATE，弹出浮层绝不抢夺焦点、绝不触发中岛 WA_INACTIVE 意外收起
    m_duoPopupHwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
        L"LiquidGlassDuoQuickPopup", L"", WS_POPUP,
        px, py, m_duoPopupW, m_duoPopupH,
        nullptr, nullptr, hInst, this);
    if (!m_duoPopupHwnd) {
        m_duoPopupMode = 0;
        return;
    }
    ApplyFramelessDwmAttributes(m_duoPopupHwnd);

    auto& g = m_ctx->Graphics();
    Microsoft::WRL::ComPtr<IDXGISurface> surf;
    if (!g.CreateD2DDeviceContext(m_popupD2d) ||
        !g.CreateSwapChainForComposition(static_cast<UINT>(m_duoPopupW), static_cast<UINT>(m_duoPopupH), m_popupSwapChain) ||
        FAILED(m_popupSwapChain->GetBuffer(0, IID_PPV_ARGS(&surf)))) {
        HideDuoQuickPopup();
        return;
    }
    const float dpi = 96.0f * m_dpiScale;
    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        dpi, dpi);
    if (FAILED(m_popupD2d->CreateBitmapFromDxgiSurface(surf.Get(), &props, &m_popupTargetBmp))) {
        HideDuoQuickPopup();
        return;
    }
    m_popupD2d->SetDpi(dpi, dpi);
    m_popupD2d->SetTarget(m_popupTargetBmp.Get());

    if (mode == 3) {
        // 辅助：将 32x32 预乘 BGRA 托盘像素自动裁掉多余透明边距并居中归一化（88% 视框），与 IconCache 图标大小对齐
        auto createNormalizedBgraIcon = [&](const std::vector<uint8_t>& bgra) -> Microsoft::WRL::ComPtr<ID2D1Bitmap1> {
            Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp;
            if (!m_popupD2d || bgra.size() != kTrayIconBytes) return bmp;
            constexpr uint32_t kS = kTrayIconSize;
            uint32_t minX = kS, minY = kS, maxX = 0, maxY = 0;
            bool anyOpaque = false;
            for (uint32_t y = 0; y < kS; ++y) {
                for (uint32_t x = 0; x < kS; ++x) {
                    if (bgra[(y * kS + x) * 4 + 3] > 12) {
                        minX = std::min(minX, x);
                        minY = std::min(minY, y);
                        maxX = std::max(maxX, x);
                        maxY = std::max(maxY, y);
                        anyOpaque = true;
                    }
                }
            }
            const uint8_t* uploadPtr = bgra.data();
            std::vector<uint8_t> normBuf;
            if (anyOpaque && maxX >= minX && maxY >= minY) {
                const uint32_t bw = maxX - minX + 1;
                const uint32_t bh = maxY - minY + 1;
                const uint32_t side = std::max(bw, bh);
                // 若有效区域明显小于画布（存在大量透明留白），双线性重采样居中到 88% 视框
                if (side < kS - 4 && side >= 6) {
                    normBuf.assign(kTrayIconBytes, 0);
                    const float targetSide = static_cast<float>(kS) * 0.88f;
                    const float scale = static_cast<float>(side) / targetSide;
                    const float dstOffX = (static_cast<float>(kS) - static_cast<float>(bw) / scale) * 0.5f;
                    const float dstOffY = (static_cast<float>(kS) - static_cast<float>(bh) / scale) * 0.5f;
                    for (uint32_t dy = 0; dy < kS; ++dy) {
                        const float sy = (static_cast<float>(dy) + 0.5f - dstOffY) * scale + static_cast<float>(minY) - 0.5f;
                        if (sy < -0.5f || sy > static_cast<float>(kS) - 0.5f) continue;
                        const int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, static_cast<int>(kS - 1));
                        const int y1 = std::clamp(y0 + 1, 0, static_cast<int>(kS - 1));
                        const float fy = std::clamp(sy - static_cast<float>(y0), 0.0f, 1.0f);
                        for (uint32_t dx = 0; dx < kS; ++dx) {
                            const float sx = (static_cast<float>(dx) + 0.5f - dstOffX) * scale + static_cast<float>(minX) - 0.5f;
                            if (sx < -0.5f || sx > static_cast<float>(kS) - 0.5f) continue;
                            const int x0 = std::clamp(static_cast<int>(std::floor(sx)), 0, static_cast<int>(kS - 1));
                            const int x1 = std::clamp(x0 + 1, 0, static_cast<int>(kS - 1));
                            const float fx = std::clamp(sx - static_cast<float>(x0), 0.0f, 1.0f);
                            for (int c = 0; c < 4; ++c) {
                                const float p00 = static_cast<float>(bgra[(static_cast<size_t>(y0) * kS + x0) * 4 + c]);
                                const float p10 = static_cast<float>(bgra[(static_cast<size_t>(y0) * kS + x1) * 4 + c]);
                                const float p01 = static_cast<float>(bgra[(static_cast<size_t>(y1) * kS + x0) * 4 + c]);
                                const float p11 = static_cast<float>(bgra[(static_cast<size_t>(y1) * kS + x1) * 4 + c]);
                                const float val = (p00 * (1.0f - fx) + p10 * fx) * (1.0f - fy) +
                                                  (p01 * (1.0f - fx) + p11 * fx) * fy;
                                normBuf[(dy * kS + dx) * 4 + c] = static_cast<uint8_t>(std::clamp(std::lround(val), 0l, 255l));
                            }
                        }
                    }
                    uploadPtr = normBuf.data();
                }
            }
            D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            m_popupD2d->CreateBitmap(D2D1::SizeU(kS, kS), uploadPtr, kS * 4, &bp, &bmp);
            return bmp;
        };

        // 为每个后台托盘项在 m_popupD2d 上加载真实适配图标
        m_popupD2d->SetTarget(nullptr);
        for (auto& entry : m_trayOverflowItems) {
            entry.icon.Reset();
            std::wstring exeLower;
            std::wstring pathLower;
            if (!entry.exePath.empty()) {
                pathLower = entry.exePath;
                std::transform(pathLower.begin(), pathLower.end(), pathLower.begin(), [](wchar_t c) {
                    return static_cast<wchar_t>(std::towlower(c));
                });
                exeLower = std::filesystem::path(pathLower).filename().wstring();
            }
            const bool isGenericHost = (exeLower == L"explorer.exe" || exeLower == L"rundll32.exe" || exeLower == L"svchost.exe");
            const bool isWindowsApps = (pathLower.find(L"\\windowsapps\\") != std::wstring::npos);

            if (isGenericHost) {
                // 系统蓝牙/安全弹出/安全中心等：优先用真实托盘 BGRA（如无再取系统组件高清原生图标）
                if (entry.hasBgra && entry.iconBgra.size() == kTrayIconBytes) {
                    entry.icon = createNormalizedBgraIcon(entry.iconBgra);
                }
                if (!entry.icon) {
                    std::wstring sysIconSrc;
                    if (entry.name.find(L"蓝牙") != std::wstring::npos || entry.name.find(L"Bluetooth") != std::wstring::npos) {
                        sysIconSrc = L"C:\\Windows\\System32\\bthprops.cpl";
                    } else if (entry.name.find(L"安全删除") != std::wstring::npos || entry.name.find(L"Safely Remove") != std::wstring::npos) {
                        sysIconSrc = L"C:\\Windows\\System32\\hotplug.dll";
                    } else if (entry.name.find(L"安全") != std::wstring::npos || entry.name.find(L"Security") != std::wstring::npos) {
                        sysIconSrc = L"C:\\Windows\\System32\\SecurityHealthSystray.exe";
                    }
                    if (!sysIconSrc.empty()) {
                        entry.icon = m_ctx->Icons().GetIconBitmap(
                            m_popupD2d.Get(), m_ctx->Graphics().WICFactory(),
                            sysIconSrc, sysIconSrc, 0, 64);
                    }
                }
            } else if (isWindowsApps && entry.hasBgra && entry.iconBgra.size() == kTrayIconBytes) {
                // MSIX / UWP 应用（如 ChatGPT 等）：exe 往往无 Win32 图标资源，优先用真实托盘 BGRA
                entry.icon = createNormalizedBgraIcon(entry.iconBgra);
            } else if (!entry.exePath.empty()) {
                // 普通桌面应用优先使用 64px 高清应用图标（消除 32px 低像素发糊）
                entry.icon = m_ctx->Icons().GetIconBitmap(
                    m_popupD2d.Get(), m_ctx->Graphics().WICFactory(),
                    entry.exePath, entry.exePath, 0, 64);
            }
            if (!entry.icon && entry.hasBgra && entry.iconBgra.size() == kTrayIconBytes) {
                entry.icon = createNormalizedBgraIcon(entry.iconBgra);
            }
        }
        m_popupD2d->SetTarget(m_popupTargetBmp.Get());
    }

    IDCompositionDesktopDevice* dcomp = g.DCompDevice();
    if (!dcomp ||
        FAILED(dcomp->CreateTargetForHwnd(m_duoPopupHwnd, TRUE, &m_popupDcompTarget)) ||
        FAILED(dcomp->CreateVisual(&m_popupDcompVisual)) ||
        FAILED(m_popupDcompVisual->SetContent(m_popupSwapChain.Get())) ||
        FAILED(m_popupDcompTarget->SetRoot(m_popupDcompVisual.Get())) ||
        FAILED(dcomp->Commit())) {
        HideDuoQuickPopup();
        return;
    }

    ShowWindow(m_duoPopupHwnd, SW_SHOWNOACTIVATE);
    ClickAuditLog::Instance().Log("DUO", "ShowDuoQuickPopup SHOWN hwnd=0x%p mode=%d rect=(%d,%d)[%dx%d]",
        static_cast<void*>(m_duoPopupHwnd), mode, px, py, m_duoPopupW, m_duoPopupH);
    // 仅在浮窗打开期间挂装轻量鼠标点击钩子，点击桌面/其他区域或再点 ^ 立即关闭，关闭即卸载（空闲 0 占用）
    g_activePopupHookOwner = this;
    g_activePopupHwnd = m_duoPopupHwnd;
    g_activePopupGlassHwnd = m_glassBgHwnd;
    if (!m_popupMouseHook) {
        m_popupMouseHook = SetWindowsHookExW(WH_MOUSE_LL, &StatusBarModule::PopupOutsideMouseHookProc, nullptr, 0);
    }
    m_duoLeaveAt = 0;
    if (m_glassBgHwnd && m_duoTargetExpanded) {
        SetTimer(m_glassBgHwnd, kTimerDuoHoverGuard, 50, nullptr);
    }
    RenderDuoQuickPopup();
}

void StatusBarModule::HandleDuoPopupSliderAt(int sliderId, float dipX) {
    if (!m_ctx) return;
    const float trackL = 48.0f;
    const float trackR = static_cast<float>(m_duoPopupW) / m_dpiScale - 48.0f;
    if (trackR <= trackL + 4.0f) {
        return;
    }
    const float v = std::clamp((dipX - trackL) / (trackR - trackL), 0.0f, 1.0f);
    if (sliderId == 1) {
        m_ctx->Brightness().SetBrightnessAsync(static_cast<int>(std::lround(v * 100.0f)));
        RenderDuoQuickPopup();
    } else if (sliderId == 2) {
        auto& audio = m_ctx->Audio();
        if (audio.IsMuted() && v > 0.01f) {
            audio.ToggleMute();
        }
        audio.SetVolume(v);
        RenderDuoQuickPopup();
        m_barDirty = true;
        RenderBarFrame();
    }
}

void StatusBarModule::RenderDuoQuickPopup() {
    if (!m_popupD2d || !m_popupSwapChain || !m_ctx || !m_duoPopupHwnd) {
        return;
    }
    using Microsoft::WRL::ComPtr;
    const float wDip = static_cast<float>(m_duoPopupW) / m_dpiScale;
    const float hDip = static_cast<float>(m_duoPopupH) / m_dpiScale;

    if (!m_popupTitleFormat && m_ctx->Graphics().DWriteFactory()) {
        m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
            L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            11.5f, L"zh-CN", &m_popupTitleFormat);
        if (m_popupTitleFormat) {
            m_popupTitleFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            m_popupTitleFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{};
            trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
            ComPtr<IDWriteInlineObject> ellipsis;
            if (SUCCEEDED(m_ctx->Graphics().DWriteFactory()->CreateEllipsisTrimmingSign(m_popupTitleFormat.Get(), &ellipsis))) {
                m_popupTitleFormat->SetTrimming(&trim, ellipsis.Get());
            }
        }
    }
    if (!m_popupBodyFormat && m_ctx->Graphics().DWriteFactory()) {
        m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
            L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            11.0f, L"zh-CN", &m_popupBodyFormat);
        if (m_popupBodyFormat) {
            m_popupBodyFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }

    RECT wr{};
    GetWindowRect(m_duoPopupHwnd, &wr);
    const D2D1_RECT_F card = D2D1::RectF(1.0f, 1.0f, wDip - 1.0f, hDip - 1.0f);

    m_popupD2d->BeginDraw();
    m_popupD2d->SetTransform(D2D1::Matrix3x2F::Identity());
    m_popupD2d->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    const ThemePalette pal = m_ctx->CurrentThemePalette();
    m_ctx->ApplyCaptureAffinity(m_duoPopupHwnd);
    GlassBackdrop::DrawLiquidGlassSurface(
        m_popupD2d.Get(),
        m_ctx->Graphics().D2DFactory(),
        m_ctx->Graphics().BlurredWallpaper(),
        m_monitorRect,
        card,
        16.0f,
        static_cast<float>(wr.left),
        static_cast<float>(wr.top),
        m_dpiScale,
        1.0f,
        pal.isLight,
        false);
    ComPtr<ID2D1SolidColorBrush> surfTint;
    if (SUCCEEDED(m_popupD2d->CreateSolidColorBrush(pal.surfaceFill, &surfTint))) {
        m_popupD2d->FillRoundedRectangle(D2D1::RoundedRect(card, 16.0f, 16.0f), surfTint.Get());
    }
    ComPtr<ID2D1SolidColorBrush> borderBr;
    if (SUCCEEDED(m_popupD2d->CreateSolidColorBrush(pal.innerHighlightTop, &borderBr))) {
        m_popupD2d->DrawRoundedRectangle(D2D1::RoundedRect(card, 16.0f, 16.0f), borderBr.Get(), 0.9f);
    }

    ComPtr<ID2D1SolidColorBrush> whiteBr, dimBr, trackBr;
    m_popupD2d->CreateSolidColorBrush(pal.textPrimary, &whiteBr);
    m_popupD2d->CreateSolidColorBrush(pal.textSecondary, &dimBr);
    m_popupD2d->CreateSolidColorBrush(pal.subPillStroke, &trackBr);

    if (m_duoPopupMode == 1) {
        // 统一亮度 + 音量液态玻璃控制浮层（上排亮度 ☀️ + 滑块 + %，下排静音切换 🔊 + 滑块 + %）
        const float trackL = 48.0f;
        const float trackR = wDip - 48.0f;
        const float trackH = 4.5f;

        auto drawSliderRow = [&](float cy, wchar_t glyph, float frac, int pct) {
            if (m_duoFluentFormat && whiteBr) {
                m_popupD2d->DrawTextW(&glyph, 1, m_duoFluentFormat.Get(),
                                      D2D1::RectF(12.0f, cy - 14.0f, 40.0f, cy + 14.0f), whiteBr.Get());
            }
            if (trackBr) {
                m_popupD2d->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(trackL, cy - trackH * 0.5f, trackR, cy + trackH * 0.5f), 2.25f, 2.25f),
                    trackBr.Get());
            }
            const float thumbX = trackL + (trackR - trackL) * std::clamp(frac, 0.0f, 1.0f);
            if (whiteBr && thumbX > trackL + 1.0f) {
                m_popupD2d->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(trackL, cy - trackH * 0.5f, thumbX, cy + trackH * 0.5f), 2.25f, 2.25f),
                    whiteBr.Get());
            }
            if (whiteBr) {
                m_popupD2d->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, cy), 6.0f, 6.0f), whiteBr.Get());
            }
            if (m_popupTitleFormat && whiteBr) {
                wchar_t pctBuf[16]{};
                swprintf_s(pctBuf, L"%d%%", std::clamp(pct, 0, 100));
                m_popupTitleFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                m_popupD2d->DrawTextW(pctBuf, static_cast<UINT32>(wcslen(pctBuf)), m_popupTitleFormat.Get(),
                                      D2D1::RectF(wDip - 46.0f, cy - 12.0f, wDip - 12.0f, cy + 12.0f), whiteBr.Get());
                m_popupTitleFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            }
        };

        // 上排：屏幕亮度（WMI eDP / DDC/CI）
        const int briPct = m_ctx->Brightness().BrightnessPercent();
        drawSliderRow(28.0f, L'\uE706', static_cast<float>(briPct) / 100.0f, briPct);

        // 中间极细分隔线
        ComPtr<ID2D1SolidColorBrush> sepBr;
        if (SUCCEEDED(m_popupD2d->CreateSolidColorBrush(pal.subPillStroke, &sepBr))) {
            m_popupD2d->DrawLine(D2D1::Point2F(16.0f, 52.0f), D2D1::Point2F(wDip - 16.0f, 52.0f), sepBr.Get(), 0.75f);
        }

        // 下排：系统音量（Core Audio）
        const auto& audio = m_ctx->Audio();
        const float vol = audio.IsMuted() ? 0.0f : audio.Volume();
        const wchar_t volGlyph = audio.IsMuted() ? L'\uE74F'
            : (vol <= 0.01f ? L'\uE992' : (vol <= 0.33f ? L'\uE993' : (vol <= 0.66f ? L'\uE994' : L'\uE995')));
        drawSliderRow(76.0f, volGlyph, vol, static_cast<int>(std::lround(vol * 100.0f)));
    } else if (m_duoPopupMode == 2) {
        // 电池信息轻浮层：区分无电池台式机（交流供电）与笔记本电池
        SYSTEM_POWER_STATUS ps{};
        const bool okPs = GetSystemPowerStatus(&ps) != FALSE;
        const bool noBattery = !okPs || ps.BatteryFlag == 128 || ps.BatteryLifePercent == 255;
        int pct = 100;
        bool charging = true;
        DWORD lifeSec = static_cast<DWORD>(-1);
        if (!noBattery) {
            pct = std::clamp(static_cast<int>(ps.BatteryLifePercent), 0, 100);
            charging = (ps.ACLineStatus == 1) || ((ps.BatteryFlag & 8) != 0);
            lifeSec = ps.BatteryLifeTime;
        }
        if (m_popupTitleFormat && whiteBr) {
            wchar_t title[48]{};
            if (noBattery) {
                wcscpy_s(title, L"交流电源  ·  台式机供电");
            } else {
                swprintf_s(title, L"电池  %d%%  %s", pct, charging ? L"· 正在充电" : L"· 使用电池");
            }
            m_popupD2d->DrawTextW(title, static_cast<UINT32>(wcslen(title)), m_popupTitleFormat.Get(),
                                  D2D1::RectF(14.0f, 10.0f, wDip - 14.0f, 30.0f), whiteBr.Get());
        }
        if (m_popupBodyFormat && dimBr) {
            wchar_t sub[64]{};
            if (noBattery) {
                wcscpy_s(sub, L"未检测到内置电池，已直连市电");
            } else if (charging) {
                wcscpy_s(sub, L"已接通电源，电池健康运行中");
            } else if (lifeSec != static_cast<DWORD>(-1) && lifeSec > 60) {
                swprintf_s(sub, L"预计可用约 %u 小时 %u 分钟", lifeSec / 3600u, (lifeSec % 3600u) / 60u);
            } else {
                wcscpy_s(sub, L"正在估算剩余使用时间...");
            }
            m_popupD2d->DrawTextW(sub, static_cast<UINT32>(wcslen(sub)), m_popupBodyFormat.Get(),
                                  D2D1::RectF(14.0f, 30.0f, wDip - 14.0f, 48.0f), dimBr.Get());
        }
        // 进度条
        const float barL = 14.0f;
        const float barR = wDip - 14.0f;
        if (trackBr) {
            m_popupD2d->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(barL, 54.0f, barR, 60.0f), 3.0f, 3.0f), trackBr.Get());
        }
        ComPtr<ID2D1SolidColorBrush> fillBr;
        const D2D1_COLOR_F fc = (noBattery || charging)
            ? D2D1::ColorF(0.188f, 0.820f, 0.345f, 0.96f)
            : (pct <= 20 ? D2D1::ColorF(1.0f, 0.271f, 0.227f, 0.96f) : pal.accent);
        if (SUCCEEDED(m_popupD2d->CreateSolidColorBrush(fc, &fillBr))) {
            const float fw = (barR - barL) * (static_cast<float>(pct) / 100.0f);
            if (fw > 2.0f) {
                m_popupD2d->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(barL, 54.0f, barL + fw, 60.0f), 3.0f, 3.0f), fillBr.Get());
            }
        }
        // 底部轻按钮：打开 Vellum 控制中心
        const D2D1_RECT_F btn = D2D1::RectF(14.0f, 67.0f, wDip - 14.0f, 86.0f);
        ComPtr<ID2D1SolidColorBrush> btnBg;
        if (SUCCEEDED(m_popupD2d->CreateSolidColorBrush(pal.subPillFill, &btnBg))) {
            m_popupD2d->FillRoundedRectangle(D2D1::RoundedRect(btn, 6.0f, 6.0f), btnBg.Get());
        }
        if (m_popupBodyFormat && whiteBr) {
            m_popupBodyFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            const wchar_t* btxt = L"打开 Vellum 控制中心（电源/音频/Wi-Fi）";
            m_popupD2d->DrawTextW(btxt, static_cast<UINT32>(wcslen(btxt)), m_popupBodyFormat.Get(), btn, whiteBr.Get());
            m_popupBodyFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
    } else if (m_duoPopupMode == 3) {
        // 5 列晶莹液态玻璃后台托盘网格（单行截断标题 + 多开实例编号角标，支持左键/双击/右键原生交互）
        // 统计同名/同 exe 多开次数，给多开实例标序号
        std::unordered_map<std::wstring, int> totalCountByKey;
        std::vector<int> dupIndex(m_trayOverflowItems.size(), 0);
        for (const auto& it : m_trayOverflowItems) {
            const std::wstring k = !it.exePath.empty() ? it.exePath : it.name;
            totalCountByKey[k] += 1;
        }
        std::unordered_map<std::wstring, int> seenSoFar;
        for (size_t i = 0; i < m_trayOverflowItems.size(); ++i) {
            const std::wstring k = !m_trayOverflowItems[i].exePath.empty() ? m_trayOverflowItems[i].exePath : m_trayOverflowItems[i].name;
            const int cur = ++seenSoFar[k];
            if (totalCountByKey[k] > 1) {
                dupIndex[i] = cur;
            }
        }

        std::wstring hdr = L"系统托盘 (" + std::to_wstring(m_trayOverflowItems.size()) + L")";
        if (m_trayOverflowHover >= 0 && m_trayOverflowHover < static_cast<int>(m_trayOverflowItems.size())) {
            std::wstring raw = m_trayOverflowItems[static_cast<size_t>(m_trayOverflowHover)].name;
            // 把换行符折叠为空格分隔符，防止多行 tooltip 撑爆顶栏
            std::wstring clean;
            clean.reserve(raw.size());
            bool prevSpace = false;
            for (wchar_t ch : raw) {
                if (ch == L'\r' || ch == L'\n' || ch == L'\t') {
                    if (!clean.empty() && !prevSpace) {
                        clean += L" · ";
                        prevSpace = true;
                    }
                } else {
                    clean.push_back(ch);
                    prevSpace = false;
                }
            }
            if (dupIndex[static_cast<size_t>(m_trayOverflowHover)] > 0) {
                clean += L" (" + std::to_wstring(dupIndex[static_cast<size_t>(m_trayOverflowHover)]) + L")";
            }
            hdr = std::move(clean);
        }
        if (m_popupTitleFormat && whiteBr) {
            m_popupD2d->DrawTextW(hdr.c_str(), static_cast<UINT32>(hdr.size()), m_popupTitleFormat.Get(),
                                  D2D1::RectF(12.0f, 8.0f, wDip - 12.0f, 28.0f), whiteBr.Get());
        }
        // 顶栏细微玻璃分隔线
        ComPtr<ID2D1SolidColorBrush> sepBr;
        if (SUCCEEDED(m_popupD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), &sepBr))) {
            m_popupD2d->DrawLine(D2D1::Point2F(12.0f, 31.0f), D2D1::Point2F(wDip - 12.0f, 31.0f), sepBr.Get(), 0.75f);
        }
        if (m_trayOverflowItems.empty()) {
            if (m_popupBodyFormat && dimBr) {
                const wchar_t* emptyTxt = L"当前无后台托盘图标";
                m_popupD2d->DrawTextW(emptyTxt, static_cast<UINT32>(wcslen(emptyTxt)), m_popupBodyFormat.Get(),
                                      D2D1::RectF(12.0f, 38.0f, wDip - 12.0f, 62.0f), dimBr.Get());
            }
        } else {
            ComPtr<ID2D1SolidColorBrush> hovBr, hovRim, badgeBgBr;
            m_popupD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f), &hovBr);
            m_popupD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.36f), &hovRim);
            m_popupD2d->CreateSolidColorBrush(D2D1::ColorF(0.10f, 0.12f, 0.16f, 0.84f), &badgeBgBr);
            ComPtr<IDWriteTextFormat> badgeFmt;
            if (m_ctx && m_ctx->Graphics().DWriteFactory()) {
                if (SUCCEEDED(m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
                        L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
                        DWRITE_FONT_STRETCH_NORMAL, 8.5f, L"zh-CN", &badgeFmt)) && badgeFmt) {
                    badgeFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    badgeFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                }
            }
            constexpr int kCols = 5;
            constexpr float kCell = 40.0f;
            constexpr float kStartX = 12.0f;
            constexpr float kStartY = 36.0f;
            for (int i = 0; i < static_cast<int>(m_trayOverflowItems.size()); ++i) {
                const int col = i % kCols;
                const int row = i / kCols;
                const float x0 = kStartX + static_cast<float>(col) * kCell;
                const float y0 = kStartY + static_cast<float>(row) * kCell;
                const D2D1_RECT_F cellR = D2D1::RectF(x0 + 2.0f, y0 + 2.0f, x0 + kCell - 2.0f, y0 + kCell - 2.0f);
                if (i == m_trayOverflowHover && hovBr) {
                    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(cellR, 10.0f, 10.0f);
                    m_popupD2d->FillRoundedRectangle(rr, hovBr.Get());
                    if (hovRim) {
                        m_popupD2d->DrawRoundedRectangle(rr, hovRim.Get(), 0.85f);
                    }
                }
                const auto& entry = m_trayOverflowItems[static_cast<size_t>(i)];
                if (entry.icon) {
                    m_popupD2d->DrawBitmap(entry.icon.Get(),
                        D2D1::RectF(x0 + 8.0f, y0 + 8.0f, x0 + 32.0f, y0 + 32.0f),
                        1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                } else if (whiteBr) {
                    m_popupD2d->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x0 + 20.0f, y0 + 20.0f), 5.5f, 5.5f), whiteBr.Get());
                }
                // 多开实例右下角数字角标（如 2 个微信 / 2 个雷电模拟器）
                const int dIdx = dupIndex[static_cast<size_t>(i)];
                if (dIdx > 0 && badgeBgBr && whiteBr && badgeFmt) {
                    const D2D1_RECT_F br = D2D1::RectF(x0 + 24.5f, y0 + 24.5f, x0 + 36.5f, y0 + 36.5f);
                    const D2D1_ROUNDED_RECT brr = D2D1::RoundedRect(br, 6.0f, 6.0f);
                    m_popupD2d->FillRoundedRectangle(brr, badgeBgBr.Get());
                    if (hovRim) {
                        m_popupD2d->DrawRoundedRectangle(brr, hovRim.Get(), 0.65f);
                    }
                    const std::wstring numStr = std::to_wstring(dIdx);
                    m_popupD2d->DrawTextW(numStr.c_str(), static_cast<UINT32>(numStr.size()),
                                          badgeFmt.Get(), br, whiteBr.Get());
                }
            }
        }
    } else if (m_duoPopupMode == 4) {
        // 4. 自绘液态玻璃月历浮窗（月份切换 + 今日高亮 + 一键系统通知中心 Win+N）
        SYSTEMTIME lt{};
        GetLocalTime(&lt);
        if (m_calYear <= 0 || m_calMonth < 1 || m_calMonth > 12) {
            m_calYear = static_cast<int>(lt.wYear);
            m_calMonth = static_cast<int>(lt.wMonth);
        }
        auto daysInMonth = [](int y, int m) -> int {
            static const int d[12] = { 31,28,31,30,31,30,31,31,30,31,30,31 };
            int res = d[std::clamp(m, 1, 12) - 1];
            if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0))) res = 29;
            return res;
        };
        // Zeller/Sakamoto 星期计算：返回 0=周一 .. 6=周日
        auto weekdayMon0 = [](int y, int m, int d) -> int {
            static const int t[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
            int yy = y - (m < 3 ? 1 : 0);
            int sun0 = (yy + yy / 4 - yy / 100 + yy / 400 + t[m - 1] + d) % 7;
            return (sun0 + 6) % 7;
        };

        ComPtr<ID2D1SolidColorBrush> accentBr, subBtnBr, whiteOnAccBr;
        m_popupD2d->CreateSolidColorBrush(pal.accent, &accentBr);
        m_popupD2d->CreateSolidColorBrush(pal.subPillFill, &subBtnBr);
        m_popupD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.98f), &whiteOnAccBr);

        // 顶栏：YYYY 年 M 月 + [ < ] [今] [ > ]
        wchar_t ymBuf[32]{};
        swprintf_s(ymBuf, L"%d 年 %d 月", m_calYear, m_calMonth);
        if (m_popupTitleFormat && whiteBr) {
            m_popupD2d->DrawTextW(ymBuf, static_cast<UINT32>(wcslen(ymBuf)), m_popupTitleFormat.Get(),
                                  D2D1::RectF(14.0f, 12.0f, wDip - 108.0f, 34.0f), whiteBr.Get());
        }
        auto drawSmallBtn = [&](const D2D1_RECT_F& r, const wchar_t* label) {
            if (subBtnBr) m_popupD2d->FillRoundedRectangle(D2D1::RoundedRect(r, 6.0f, 6.0f), subBtnBr.Get());
            if (m_popupBodyFormat && whiteBr) {
                m_popupBodyFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                m_popupD2d->DrawTextW(label, static_cast<UINT32>(wcslen(label)), m_popupBodyFormat.Get(), r, whiteBr.Get());
                m_popupBodyFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            }
        };
        drawSmallBtn(D2D1::RectF(wDip - 102.0f, 12.0f, wDip - 76.0f, 34.0f), L"‹");
        drawSmallBtn(D2D1::RectF(wDip - 72.0f, 12.0f, wDip - 44.0f, 34.0f), L"今");
        drawSmallBtn(D2D1::RectF(wDip - 40.0f, 12.0f, wDip - 14.0f, 34.0f), L"›");

        // 星期头
        static const wchar_t* kWk[7] = { L"一", L"二", L"三", L"四", L"五", L"六", L"日" };
        const float gridL = 12.0f;
        const float cellW = (wDip - 24.0f) / 7.0f;
        const float wkY = 40.0f;
        if (m_popupBodyFormat && dimBr) {
            m_popupBodyFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            for (int c = 0; c < 7; ++c) {
                m_popupD2d->DrawTextW(kWk[c], 1, m_popupBodyFormat.Get(),
                    D2D1::RectF(gridL + c * cellW, wkY, gridL + (c + 1) * cellW, wkY + 20.0f), dimBr.Get());
            }
        }

        // 6x7 日期矩阵
        const int firstCol = weekdayMon0(m_calYear, m_calMonth, 1);
        const int dim = daysInMonth(m_calYear, m_calMonth);
        const int prevM = (m_calMonth == 1) ? 12 : (m_calMonth - 1);
        const int prevY = (m_calMonth == 1) ? (m_calYear - 1) : m_calYear;
        const int prevDim = daysInMonth(prevY, prevM);
        const float dayStartY = 62.0f;
        const float cellH = 30.0f;

        for (int idx = 0; idx < 42; ++idx) {
            const int row = idx / 7;
            const int col = idx % 7;
            const float x0 = gridL + col * cellW;
            const float y0 = dayStartY + row * cellH;
            const D2D1_RECT_F cr = D2D1::RectF(x0, y0, x0 + cellW, y0 + cellH);

            int dayNum = 0;
            bool inCurMonth = true;
            if (idx < firstCol) {
                dayNum = prevDim - (firstCol - 1 - idx);
                inCurMonth = false;
            } else if (idx >= firstCol + dim) {
                dayNum = (idx - firstCol - dim) + 1;
                inCurMonth = false;
            } else {
                dayNum = idx - firstCol + 1;
            }

            const bool isToday = inCurMonth && (m_calYear == static_cast<int>(lt.wYear)) &&
                                 (m_calMonth == static_cast<int>(lt.wMonth)) && (dayNum == static_cast<int>(lt.wDay));
            if (isToday && accentBr) {
                const float cx = (cr.left + cr.right) * 0.5f;
                const float cy = (cr.top + cr.bottom) * 0.5f;
                m_popupD2d->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 12.0f, 12.0f), accentBr.Get());
            }
            if (m_popupBodyFormat) {
                wchar_t dbuf[8]{};
                swprintf_s(dbuf, L"%d", dayNum);
                ID2D1Brush* br = isToday ? whiteOnAccBr.Get() : (inCurMonth ? whiteBr.Get() : dimBr.Get());
                if (br) {
                    m_popupD2d->DrawTextW(dbuf, static_cast<UINT32>(wcslen(dbuf)), m_popupBodyFormat.Get(), cr, br);
                }
            }
        }
        if (m_popupBodyFormat) m_popupBodyFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

        // 底部双按钮：系统通知中心 (Win+N) + Vellum 控制中心
        const float btnY = hDip - 36.0f;
        const float halfW = (wDip - 34.0f) * 0.5f;
        drawSmallBtn(D2D1::RectF(14.0f, btnY, 14.0f + halfW, hDip - 12.0f), L"系统通知 (Win+N)");
        drawSmallBtn(D2D1::RectF(20.0f + halfW, btnY, wDip - 14.0f, hDip - 12.0f), L"控制中心");
    }

    if (SUCCEEDED(m_popupD2d->EndDraw())) {
        if (SUCCEEDED(m_popupSwapChain->Present(0, 0))) {
            if (IDCompositionDesktopDevice* dcomp = m_ctx->Graphics().DCompDevice()) {
                dcomp->Commit();
            }
        }
    }
}

LRESULT CALLBACK StatusBarModule::DuoPopupWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    StatusBarModule* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<StatusBarModule*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<StatusBarModule*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (!self) {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }
    if (msg == WM_KEYDOWN && wParam == VK_ESCAPE) {
        self->HideDuoQuickPopup();
        return 0;
    }
    if (msg == WM_MOUSEWHEEL && self->m_duoPopupMode == 1 && self->m_ctx) {
        const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ScreenToClient(hwnd, &pt);
        const float yDip = static_cast<float>(pt.y) / self->m_dpiScale;
        const float hDip = static_cast<float>(self->m_duoPopupH) / self->m_dpiScale;
        if (yDip < hDip * 0.5f) {
            const int step = (delta > 0) ? 5 : -5;
            self->m_ctx->Brightness().SetBrightnessAsync(std::clamp(self->m_ctx->Brightness().BrightnessPercent() + step, 0, 100));
            self->RenderDuoQuickPopup();
        } else {
            const float step = (delta > 0) ? 0.04f : -0.04f;
            auto& audio = self->m_ctx->Audio();
            audio.SyncFromEndpoint();
            if (audio.IsMuted() && step > 0.0f) {
                audio.ToggleMute();
            }
            audio.SetVolume(std::clamp(audio.Volume() + step, 0.0f, 1.0f));
            self->RenderDuoQuickPopup();
            self->m_barDirty = true;
            self->RenderBarFrame();
        }
        return 0;
    }
    if (msg == WM_LBUTTONDOWN) {
        const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / self->m_dpiScale;
        const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / self->m_dpiScale;
        const float wDip = static_cast<float>(self->m_duoPopupW) / self->m_dpiScale;
        const float hDip = static_cast<float>(self->m_duoPopupH) / self->m_dpiScale;
        if (self->m_duoPopupMode == 1 && self->m_ctx) {
            if (yDip < hDip * 0.5f) {
                // 上排：亮度滑块
                self->m_duoPopupDragSlider = 1;
                SetCapture(hwnd);
                self->HandleDuoPopupSliderAt(1, xDip);
            } else {
                // 下排：音量静音切换 / 音量滑块
                if (xDip <= 42.0f) {
                    self->m_ctx->Audio().ToggleMute();
                    self->RenderDuoQuickPopup();
                    self->m_barDirty = true;
                    self->RenderBarFrame();
                } else {
                    self->m_duoPopupDragSlider = 2;
                    SetCapture(hwnd);
                    self->HandleDuoPopupSliderAt(2, xDip);
                }
            }
        } else if (self->m_duoPopupMode == 2 && yDip >= 64.0f) {
            self->HideDuoQuickPopup();
            if (self->m_ctx) self->m_ctx->ToggleControlCenter();
        } else if (self->m_duoPopupMode == 4) {
            if (yDip >= 10.0f && yDip <= 36.0f) {
                if (xDip >= wDip - 102.0f && xDip <= wDip - 76.0f) {
                    if (--self->m_calMonth < 1) { self->m_calMonth = 12; --self->m_calYear; }
                    self->RenderDuoQuickPopup();
                } else if (xDip >= wDip - 72.0f && xDip <= wDip - 44.0f) {
                    SYSTEMTIME lt{};
                    GetLocalTime(&lt);
                    self->m_calYear = static_cast<int>(lt.wYear);
                    self->m_calMonth = static_cast<int>(lt.wMonth);
                    self->RenderDuoQuickPopup();
                } else if (xDip >= wDip - 40.0f && xDip <= wDip - 14.0f) {
                    if (++self->m_calMonth > 12) { self->m_calMonth = 1; ++self->m_calYear; }
                    self->RenderDuoQuickPopup();
                }
            } else if (yDip >= hDip - 38.0f) {
                const float midX = wDip * 0.5f;
                self->HideDuoQuickPopup();
                if (xDip < midX) {
                    INPUT inputs[4]{};
                    inputs[0].type = INPUT_KEYBOARD; inputs[0].ki.wVk = VK_LWIN;
                    inputs[1].type = INPUT_KEYBOARD; inputs[1].ki.wVk = 'N';
                    inputs[2].type = INPUT_KEYBOARD; inputs[2].ki.wVk = 'N'; inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
                    inputs[3].type = INPUT_KEYBOARD; inputs[3].ki.wVk = VK_LWIN; inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
                    SendInput(4, inputs, sizeof(INPUT));
                } else if (self->m_ctx) {
                    self->m_ctx->ToggleControlCenter();
                }
            }
        } else if (self->m_duoPopupMode == 3 && yDip >= 36.0f && xDip >= 12.0f) {
            const int col = static_cast<int>((xDip - 12.0f) / 40.0f);
            const int row = static_cast<int>((yDip - 36.0f) / 40.0f);
            const int idx = row * 5 + col;
            if (col >= 0 && col < 5 && idx >= 0 && idx < static_cast<int>(self->m_trayOverflowItems.size())) {
                POINT sp{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                ClientToScreen(hwnd, &sp);
                self->InvokeTrayItemByIndex(idx, WM_LBUTTONUP, sp);
            }
        }
        return 0;
    }
    if (msg == WM_RBUTTONUP && self->m_duoPopupMode == 3) {
        const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / self->m_dpiScale;
        const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / self->m_dpiScale;
        if (yDip >= 36.0f && xDip >= 12.0f) {
            const int col = static_cast<int>((xDip - 12.0f) / 40.0f);
            const int row = static_cast<int>((yDip - 36.0f) / 40.0f);
            const int idx = row * 5 + col;
            if (col >= 0 && col < 5 && idx >= 0 && idx < static_cast<int>(self->m_trayOverflowItems.size())) {
                POINT sp{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                ClientToScreen(hwnd, &sp);
                self->InvokeTrayItemByIndex(idx, WM_RBUTTONUP, sp);
            }
        }
        return 0;
    }
    if (msg == WM_LBUTTONDBLCLK && self->m_duoPopupMode == 3) {
        const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / self->m_dpiScale;
        const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / self->m_dpiScale;
        if (yDip >= 36.0f && xDip >= 12.0f) {
            const int col = static_cast<int>((xDip - 12.0f) / 40.0f);
            const int row = static_cast<int>((yDip - 36.0f) / 40.0f);
            const int idx = row * 5 + col;
            if (col >= 0 && col < 5 && idx >= 0 && idx < static_cast<int>(self->m_trayOverflowItems.size())) {
                POINT sp{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                ClientToScreen(hwnd, &sp);
                self->InvokeTrayItemByIndex(idx, WM_LBUTTONDBLCLK, sp);
            }
        }
        return 0;
    }
    if (msg == WM_MOUSEMOVE) {
        if (self->m_duoPopupDragSlider != 0 && (wParam & MK_LBUTTON) != 0) {
            const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / self->m_dpiScale;
            self->HandleDuoPopupSliderAt(self->m_duoPopupDragSlider, xDip);
            return 0;
        }
        if (self->m_duoPopupMode == 3) {
            const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / self->m_dpiScale;
            const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / self->m_dpiScale;
            int idx = -1;
            if (yDip >= 36.0f && xDip >= 12.0f) {
                const int col = static_cast<int>((xDip - 12.0f) / 40.0f);
                const int row = static_cast<int>((yDip - 36.0f) / 40.0f);
                if (col >= 0 && col < 5) {
                    const int cand = row * 5 + col;
                    if (cand >= 0 && cand < static_cast<int>(self->m_trayOverflowItems.size())) {
                        idx = cand;
                    }
                }
            }
            if (idx != self->m_trayOverflowHover) {
                self->m_trayOverflowHover = idx;
                self->RenderDuoQuickPopup();
            }
            return 0;
        }
    }
    if (msg == WM_LBUTTONUP || msg == WM_CAPTURECHANGED || msg == WM_CANCELMODE) {
        if (self->m_duoPopupDragSlider != 0) {
            self->m_duoPopupDragSlider = 0;
            if (GetCapture() == hwnd) {
                ReleaseCapture();
            }
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ============================================================================
// 左岛原生 DWM 实时画面缩略图预览浮窗（60fps 零拷贝 + 精准选窗 + 关闭窗口）
// ============================================================================

void StatusBarModule::UnregisterAllThumbnails() {
    for (auto& card : m_previewCards) {
        if (card.thumb) {
            DwmUnregisterThumbnail(card.thumb);
            card.thumb = nullptr;
        }
    }
    m_previewCards.clear();
}

void StatusBarModule::DestroyPreviewResources() {
    HidePreviewWindow();
    m_previewAppIcon.Reset();
    if (m_previewD2d) {
        m_previewD2d->SetTarget(nullptr);
    }
    m_previewTargetBmp.Reset();
    m_previewDcompVisual.Reset();
    m_previewDcompTarget.Reset();
    m_previewSwapChain.Reset();
    m_previewD2d.Reset();
    if (m_previewHitHwnd) {
        DestroyWindow(m_previewHitHwnd);
        m_previewHitHwnd = nullptr;
    }
    if (m_previewHwnd) {
        DestroyWindow(m_previewHwnd);
        m_previewHwnd = nullptr;
    }
    m_previewBufW = 0;
    m_previewBufH = 0;
    m_previewW = 0;
    m_previewH = 0;
}

void StatusBarModule::HidePreviewWindow() {
    if (m_glassBgHwnd) {
        KillTimer(m_glassBgHwnd, kTimerPreviewShow);
        KillTimer(m_glassBgHwnd, kTimerPreviewHide);
        KillTimer(m_glassBgHwnd, kTimerPreviewGuard);
        KillTimer(m_glassBgHwnd, kTimerPeekShow);
        KillTimer(m_glassBgHwnd, kTimerAsyncBarRefresh);
        KillTimer(m_glassBgHwnd, kTimerPwaIconRecheck);
    }
    m_previewLeaveAt = 0;
    m_previewOpenedFgHwnd = nullptr;
    HideAeroPeek();
    UnregisterAllThumbnails();
    m_previewAppIdx = -1;
    m_pendingPreviewIdx = -1;
    m_previewHoverCard = -1;
    m_previewHoverClose = -1;
    m_previewTrackingLeave = false;
    if (m_ctx) {
        m_ctx->Preview().CancelPendingShow(this);
        if (m_ctx->Preview().CurrentOwner() == this) {
            m_ctx->Preview().HideImmediate();
        }
    }
}

void StatusBarModule::ShowPreviewForItem(int barItemIdx) {
    if (!m_ctx || !m_glassBgHwnd || barItemIdx <= 0 || barItemIdx >= static_cast<int>(m_barItems.size())) {
        return;
    }
    auto& item = m_barItems[barItemIdx];
    item.windows.erase(std::remove_if(item.windows.begin(), item.windows.end(), [](HWND h) {
        return !h || !IsWindow(h);
    }), item.windows.end());
    item.hwnd = item.windows.empty() ? nullptr : item.windows.front();
    if (item.windows.empty()) {
        HidePreviewWindow();
        return;
    }

    HideDuoQuickPopup();
    HideAeroPeek();
    m_previewAppIdx = barItemIdx;

    const float iconCxDip = (item.rect.left + item.rect.right) * 0.5f;
    const int anchorCx = m_bgWinX + static_cast<int>(std::lround(iconCxDip * m_dpiScale));
    const int barTopPx = m_bgWinY + static_cast<int>(std::lround(m_leftPillLocal.top * m_dpiScale));
    const int dockTopPx = m_ctx->VisibleDockTopPx();
    // 消除 Y 轴与 Dock 叠压：取状态栏与可见 Dock 两者更靠上的顶边作为锚点
    const int anchorTopY = (dockTopPx > 0) ? std::min(barTopPx, dockTopPx) : barTopPx;

    RECT trigRc{};
    trigRc.left = m_bgWinX + static_cast<LONG>(std::floor(item.rect.left * m_dpiScale)) - 10;
    trigRc.top = std::min(barTopPx, anchorTopY) - 12;
    trigRc.right = m_bgWinX + static_cast<LONG>(std::ceil(item.rect.right * m_dpiScale)) + 10;
    trigRc.bottom = m_bgWinY + static_cast<LONG>(std::ceil(item.rect.bottom * m_dpiScale)) + 10;

    PreviewRequest req{};
    req.owner = this;
    req.itemKey = L"bar:" + item.exe + L":" + std::to_wstring(barItemIdx);
    req.appPath = item.fullPath;
    req.fallbackTitle = item.exe;
    req.windows = item.windows;
    req.anchorCenterX = anchorCx;
    req.anchorTopY = anchorTopY;
    req.triggerRect = trigRc;
    req.monitorRect = m_monitorRect;
    req.dpiScale = m_dpiScale;
    req.isFlashing = m_ctx->IsExeFlashing(item.exe);
    req.onWindowClosed = [this](HWND) {
        TriggerAsyncBarRefresh();
    };
    req.onWindowActivated = [](HWND) {};

    m_ctx->Preview().RequestShow(std::move(req));
    g_fullscreenHookPreviewHwnd = m_ctx->Preview().RenderHwnd();
}

void StatusBarModule::RenderPreviewWindow() {
    if (!m_previewD2d || !m_previewSwapChain || !m_ctx || !m_previewHwnd) {
        return;
    }
    using Microsoft::WRL::ComPtr;
    const float wDip = static_cast<float>(m_previewW) / m_dpiScale;
    const float hDip = static_cast<float>(m_previewH) / m_dpiScale;

    if (!m_previewTitleFormat && m_ctx->Graphics().DWriteFactory()) {
        m_ctx->Graphics().DWriteFactory()->CreateTextFormat(
            L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            11.0f, L"zh-CN", &m_previewTitleFormat);
        if (m_previewTitleFormat) {
            m_previewTitleFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            m_previewTitleFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            m_previewTitleFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{};
            trim.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
            ComPtr<IDWriteInlineObject> ellipsis;
            if (SUCCEEDED(m_ctx->Graphics().DWriteFactory()->CreateEllipsisTrimmingSign(m_previewTitleFormat.Get(), &ellipsis))) {
                m_previewTitleFormat->SetTrimming(&trim, ellipsis.Get());
            }
        }
    }

    RECT wr{};
    GetWindowRect(m_previewHwnd, &wr);
    const D2D1_RECT_F outer = D2D1::RectF(1.0f, 1.0f, wDip - 1.0f, hDip - 1.0f);

    m_previewD2d->BeginDraw();
    m_previewD2d->SetTransform(D2D1::Matrix3x2F::Identity());
    m_previewD2d->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    GlassBackdrop::DrawLiquidGlassSurface(
        m_previewD2d.Get(),
        m_ctx->Graphics().D2DFactory(),
        m_ctx->Graphics().BlurredWallpaper(),
        m_monitorRect,
        outer,
        16.0f,
        static_cast<float>(wr.left),
        static_cast<float>(wr.top),
        m_dpiScale,
        1.0f,
        m_isLightTheme,
        false);
    ComPtr<ID2D1SolidColorBrush> darkTint;
    if (SUCCEEDED(m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(0.05f, 0.07f, 0.11f, 0.54f), &darkTint))) {
        m_previewD2d->FillRoundedRectangle(D2D1::RoundedRect(outer, 16.0f, 16.0f), darkTint.Get());
    }

    ComPtr<ID2D1SolidColorBrush> whiteBr, cardBg, cardHoverBg, cardRim, cardHoverRim, closeHoverBg, alertBg, alertRim;
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.94f), &whiteBr);
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f), &cardBg);
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), &cardHoverBg);
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f), &cardRim);
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.42f), &cardHoverRim);
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(0.95f, 0.28f, 0.25f, 0.85f), &closeHoverBg);
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.42f, 0.24f, 0.18f), &alertBg);
    m_previewD2d->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.46f, 0.28f, 0.92f), &alertRim);

    for (int i = 0; i < static_cast<int>(m_previewCards.size()); ++i) {
        const auto& c = m_previewCards[i];
        const bool hov = (i == m_previewHoverCard);
        const D2D1_ROUNDED_RECT crr = D2D1::RoundedRect(c.cardRect, 10.0f, 10.0f);
        ID2D1Brush* bgBr = c.isFlashing ? alertBg.Get() : (hov ? cardHoverBg.Get() : cardBg.Get());
        ID2D1Brush* rimBr = c.isFlashing ? alertRim.Get() : (hov ? cardHoverRim.Get() : cardRim.Get());
        if (bgBr) {
            m_previewD2d->FillRoundedRectangle(crr, bgBr);
        }
        if (rimBr) {
            m_previewD2d->DrawRoundedRectangle(crr, rimBr, c.isFlashing ? 1.45f : (hov ? 1.25f : 0.85f));
        }

        // 顶部标题栏：小图标 + 新消息橙红指示点 + 窗口真实标题 + 右上角关闭按钮 ×
        float titleL = c.cardRect.left + 8.0f;
        if (m_previewAppIcon) {
            const D2D1_RECT_F ir = D2D1::RectF(c.cardRect.left + 8.0f, c.cardRect.top + 6.0f,
                                               c.cardRect.left + 22.0f, c.cardRect.top + 20.0f);
            m_previewD2d->DrawBitmap(m_previewAppIcon.Get(), ir, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            titleL += 18.0f;
        }
        if (c.isFlashing && alertRim) {
            m_previewD2d->FillEllipse(D2D1::Ellipse(D2D1::Point2F(titleL + 3.5f, c.cardRect.top + 13.0f), 3.2f, 3.2f), alertRim.Get());
            titleL += 10.0f;
        }
        if (m_previewTitleFormat && whiteBr) {
            const D2D1_RECT_F tr = D2D1::RectF(titleL, c.cardRect.top + 3.0f, c.closeRect.left - 4.0f, c.cardRect.top + 23.0f);
            m_previewD2d->DrawTextW(c.title.c_str(), static_cast<UINT32>(c.title.size()),
                                    m_previewTitleFormat.Get(), tr, whiteBr.Get());
        }

        const bool closeHov = (i == m_previewHoverClose);
        if (closeHov && closeHoverBg) {
            m_previewD2d->FillRoundedRectangle(D2D1::RoundedRect(c.closeRect, 5.0f, 5.0f), closeHoverBg.Get());
        }
        if (whiteBr) {
            const float xcx = (c.closeRect.left + c.closeRect.right) * 0.5f;
            const float xcy = (c.closeRect.top + c.closeRect.bottom) * 0.5f;
            const float hr = 3.5f;
            m_previewD2d->DrawLine(D2D1::Point2F(xcx - hr, xcy - hr), D2D1::Point2F(xcx + hr, xcy + hr), whiteBr.Get(), 1.25f);
            m_previewD2d->DrawLine(D2D1::Point2F(xcx + hr, xcy - hr), D2D1::Point2F(xcx - hr, xcy + hr), whiteBr.Get(), 1.25f);
        }

        // topmost = FALSE 时底层 DComp 玻璃位于 DWM 实时缩略图之后：用 1% alpha 保持鼠标实心命中（绝不被背后应用抢占鼠标），同时让 60/120fps DWM 画面无遮挡实时合成
        if (c.thumbRect.right > c.thumbRect.left + 4.0f && c.thumbRect.bottom > c.thumbRect.top + 4.0f) {
            m_previewD2d->PushAxisAlignedClip(c.thumbRect, D2D1_ANTIALIAS_MODE_ALIASED);
            m_previewD2d->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.01f));
            m_previewD2d->PopAxisAlignedClip();
            if (cardRim) {
                m_previewD2d->DrawRectangle(c.thumbRect, cardRim.Get(), 0.75f);
            }
        }
    }

    if (SUCCEEDED(m_previewD2d->EndDraw())) {
        if (SUCCEEDED(m_previewSwapChain->Present(0, 0))) {
            if (IDCompositionDesktopDevice* dcomp = m_ctx->Graphics().DCompDevice()) {
                dcomp->Commit();
            }
        }
    }
}

LRESULT CALLBACK StatusBarModule::PreviewHitWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    StatusBarModule* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<StatusBarModule*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self) {
            self->m_previewHitHwnd = hwnd;
        }
    } else {
        self = reinterpret_cast<StatusBarModule*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        switch (msg) {
        case WM_NCHITTEST:
            return HTCLIENT;
        case WM_ERASEBKGND: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            FillRect(hdc, &rc, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            return 1;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            FillRect(hdc, &ps.rcPaint, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_LBUTTONDOWN:
            ClickAuditLog::Instance().Log("HIT", "PreviewHit WM_LBUTTONDOWN pt=(%d,%d) cap=0x%p",
                                          GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), static_cast<void*>(GetCapture()));
            return 0;
        case WM_MOUSEMOVE:
        case WM_MOUSELEAVE:
        case WM_LBUTTONUP:
            return PreviewWndProc(hwnd, msg, wParam, lParam);
        default:
            break;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK StatusBarModule::PreviewWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    StatusBarModule* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<StatusBarModule*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<StatusBarModule*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (!self) {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }
    if (msg == WM_LBUTTONDOWN) {
        return 0;
    }
    if (msg == WM_MOUSEMOVE) {
        if (self->m_glassBgHwnd) {
            KillTimer(self->m_glassBgHwnd, kTimerPreviewHide);
        }
        if (!self->m_previewTrackingLeave) {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            TrackMouseEvent(&tme);
            self->m_previewTrackingLeave = true;
        }
        const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / self->m_dpiScale;
        const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / self->m_dpiScale;
        int hovCard = -1;
        int hovClose = -1;
        for (int i = 0; i < static_cast<int>(self->m_previewCards.size()); ++i) {
            const auto& c = self->m_previewCards[i];
            if (xDip >= c.cardRect.left && xDip <= c.cardRect.right &&
                yDip >= c.cardRect.top && yDip <= c.cardRect.bottom) {
                hovCard = i;
                if (xDip >= c.closeRect.left && xDip <= c.closeRect.right &&
                    yDip >= c.closeRect.top && yDip <= c.closeRect.bottom) {
                    hovClose = i;
                }
                break;
            }
        }
        if (hovCard != self->m_previewHoverCard || hovClose != self->m_previewHoverClose) {
            self->m_previewHoverCard = hovCard;
            self->m_previewHoverClose = hovClose;
            self->RenderPreviewWindow();
            if (self->m_glassBgHwnd) {
                KillTimer(self->m_glassBgHwnd, kTimerPeekShow);
            }
            if (hovCard >= 0 && hovClose < 0 && hovCard < static_cast<int>(self->m_previewCards.size())) {
                HWND target = self->m_previewCards[hovCard].targetHwnd;
                self->m_pendingPeekTargetHwnd = target;
                if (self->m_peekHwnd && IsWindowVisible(self->m_peekHwnd)) {
                    self->ShowAeroPeek(target);
                } else if (self->m_glassBgHwnd) {
                    SetTimer(self->m_glassBgHwnd, kTimerPeekShow, 180, nullptr);
                }
            } else {
                self->m_pendingPeekTargetHwnd = nullptr;
                self->HideAeroPeek();
            }
        }
        return 0;
    }
    if (msg == WM_MOUSELEAVE) {
        self->m_previewTrackingLeave = false;
        self->m_previewHoverCard = -1;
        self->m_previewHoverClose = -1;
        self->m_pendingPeekTargetHwnd = nullptr;
        self->HideAeroPeek();
        self->RenderPreviewWindow();
        if (self->m_glassBgHwnd) {
            KillTimer(self->m_glassBgHwnd, kTimerPeekShow);
            SetTimer(self->m_glassBgHwnd, kTimerPreviewHide, 250, nullptr);
        }
        return 0;
    }
    if (msg == WM_LBUTTONUP) {
        const float xDip = static_cast<float>(GET_X_LPARAM(lParam)) / self->m_dpiScale;
        const float yDip = static_cast<float>(GET_Y_LPARAM(lParam)) / self->m_dpiScale;
        for (int i = 0; i < static_cast<int>(self->m_previewCards.size()); ++i) {
            const auto& c = self->m_previewCards[i];
            if (xDip >= c.closeRect.left && xDip <= c.closeRect.right &&
                yDip >= c.closeRect.top && yDip <= c.closeRect.bottom) {
                HWND target = c.targetHwnd;
                if (target && IsWindow(target)) {
                    PostMessageW(target, WM_CLOSE, 0, 0);
                }
                const int appIdx = self->m_previewAppIdx;
                if (appIdx > 0 && appIdx < static_cast<int>(self->m_barItems.size())) {
                    auto& wins = self->m_barItems[appIdx].windows;
                    wins.erase(std::remove(wins.begin(), wins.end(), target), wins.end());
                    self->m_barItems[appIdx].hwnd = wins.empty() ? nullptr : wins.front();
                    self->m_barDirty = true;
                    self->RenderBarFrame();
                    if (wins.empty()) {
                        self->HidePreviewWindow();
                    } else {
                        self->ShowPreviewForItem(appIdx);
                    }
                } else {
                    self->HidePreviewWindow();
                }
                return 0;
            }
            if (xDip >= c.cardRect.left && xDip <= c.cardRect.right &&
                yDip >= c.cardRect.top && yDip <= c.cardRect.bottom) {
                HWND target = c.targetHwnd;
                self->HidePreviewWindow();
                self->ActivateSingleWindow(target);
                return 0;
            }
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ============================================================================
// 原生 DWM Aero Peek 全尺寸大窗实时预览（悬停小窗卡片 > 120ms 1:1 透出目标大窗）
// ============================================================================

LRESULT CALLBACK StatusBarModule::PeekWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }
    if (msg == WM_NCHITTEST) {
        return HTTRANSPARENT;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void StatusBarModule::HideAeroPeek() {
    if (m_glassBgHwnd) {
        KillTimer(m_glassBgHwnd, kTimerPeekShow);
    }
    m_pendingPeekTargetHwnd = nullptr;
    m_peekTargetHwnd = nullptr;
    if (m_peekThumb) {
        DwmUnregisterThumbnail(m_peekThumb);
        m_peekThumb = nullptr;
    }
    if (m_peekD2d) {
        m_peekD2d->SetTarget(nullptr);
    }
    m_peekTargetBmp.Reset();
    m_peekDcompVisual.Reset();
    m_peekDcompTarget.Reset();
    m_peekSwapChain.Reset();
    m_peekD2d.Reset();
    if (m_peekHwnd) {
        DestroyWindow(m_peekHwnd);
        m_peekHwnd = nullptr;
    }
}

void StatusBarModule::ShowAeroPeek(HWND targetHwnd) {
    if (!m_ctx || !targetHwnd || !IsWindow(targetHwnd)) {
        HideAeroPeek();
        return;
    }
    if (m_peekHwnd && m_peekTargetHwnd == targetHwnd && m_peekThumb) {
        return;
    }

    const int monW = m_monitorRect.right - m_monitorRect.left;
    const int monH = m_monitorRect.bottom - m_monitorRect.top;
    if (monW <= 0 || monH <= 0) {
        return;
    }

    // 若已存在预览窗，直接切换 DWM 缩略图句柄（零闪烁）
    if (m_peekThumb) {
        DwmUnregisterThumbnail(m_peekThumb);
        m_peekThumb = nullptr;
    }
    m_peekTargetHwnd = targetHwnd;

    if (!m_peekHwnd) {
        HINSTANCE hInst = m_ctx->Instance();
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &StatusBarModule::PeekWndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = L"LiquidGlassPeekHwnd";
        RegisterClassExW(&wc);

        m_peekHwnd = CreateWindowExW(
            WS_EX_NOREDIRECTIONBITMAP | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
            L"LiquidGlassPeekHwnd", L"", WS_POPUP,
            m_monitorRect.left, m_monitorRect.top, monW, monH,
            nullptr, nullptr, hInst, this);
        if (!m_peekHwnd) {
            m_peekTargetHwnd = nullptr;
            return;
        }

        // 用 4x4 极微 SwapChain + DComp ScaleTransform 平铺全屏 rgba(0,0,0,0.22) 轻压暗层（仅占 64 字节显存）
        auto& g = m_ctx->Graphics();
        Microsoft::WRL::ComPtr<IDXGISurface> surf;
        if (g.CreateD2DDeviceContext(m_peekD2d) &&
            g.CreateSwapChainForComposition(4, 4, m_peekSwapChain) &&
            SUCCEEDED(m_peekSwapChain->GetBuffer(0, IID_PPV_ARGS(&surf)))) {
            D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            if (SUCCEEDED(m_peekD2d->CreateBitmapFromDxgiSurface(surf.Get(), &props, &m_peekTargetBmp))) {
                m_peekD2d->SetTarget(m_peekTargetBmp.Get());
                m_peekD2d->BeginDraw();
                m_peekD2d->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.22f));
                if (SUCCEEDED(m_peekD2d->EndDraw())) {
                    m_peekSwapChain->Present(0, 0);
                }
            }
            if (IDCompositionDesktopDevice* dcomp = g.DCompDevice()) {
                Microsoft::WRL::ComPtr<IDCompositionScaleTransform> scaleXf;
                if (SUCCEEDED(dcomp->CreateTargetForHwnd(m_peekHwnd, FALSE, &m_peekDcompTarget)) &&
                    SUCCEEDED(dcomp->CreateVisual(&m_peekDcompVisual)) &&
                    SUCCEEDED(dcomp->CreateScaleTransform(&scaleXf))) {
                    scaleXf->SetScaleX(static_cast<float>(monW) / 4.0f);
                    scaleXf->SetScaleY(static_cast<float>(monH) / 4.0f);
                    m_peekDcompVisual->SetTransform(scaleXf.Get());
                    m_peekDcompVisual->SetContent(m_peekSwapChain.Get());
                    m_peekDcompTarget->SetRoot(m_peekDcompVisual.Get());
                    dcomp->Commit();
                }
            }
        }
    }

    // 计算目标窗口的真实屏幕矩形（最小化时读取 GetWindowPlacement().rcNormalPosition）
    RECT targetRc{};
    if (IsIconic(targetHwnd)) {
        WINDOWPLACEMENT wp{};
        wp.length = sizeof(wp);
        if (GetWindowPlacement(targetHwnd, &wp)) {
            targetRc = wp.rcNormalPosition;
            HMONITOR hm = MonitorFromWindow(targetHwnd, MONITOR_DEFAULTTOPRIMARY);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(hm, &mi)) {
                OffsetRect(&targetRc, mi.rcWork.left - mi.rcMonitor.left, mi.rcWork.top - mi.rcMonitor.top);
            }
        }
    } else {
        if (FAILED(DwmGetWindowAttribute(targetHwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &targetRc, sizeof(targetRc)))) {
            GetWindowRect(targetHwnd, &targetRc);
        }
    }

    if (targetRc.right <= targetRc.left || targetRc.bottom <= targetRc.top) {
        targetRc = m_monitorRect;
    }

    // 注册 1:1 硬件级 DWM 实时大窗合成
    if (SUCCEEDED(DwmRegisterThumbnail(m_peekHwnd, targetHwnd, &m_peekThumb)) && m_peekThumb) {
        DWM_THUMBNAIL_PROPERTIES tp{};
        tp.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_OPACITY | DWM_TNP_SOURCECLIENTAREAONLY;
        tp.rcDestination = RECT{
            targetRc.left - m_monitorRect.left,
            targetRc.top - m_monitorRect.top,
            targetRc.right - m_monitorRect.left,
            targetRc.bottom - m_monitorRect.top
        };
        tp.opacity = 255;
        tp.fVisible = TRUE;
        tp.fSourceClientAreaOnly = FALSE;
        DwmUpdateThumbnailProperties(m_peekThumb, &tp);
    }

    // 严格 Z 序：m_previewHwnd > m_duoHitHwnd > m_barHitHwnd > m_glassBgHwnd > m_peekHwnd > 所有普通窗口
    SetWindowPos(m_peekHwnd, HWND_TOPMOST, m_monitorRect.left, m_monitorRect.top, monW, monH,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (m_glassBgHwnd) {
        SetWindowPos(m_glassBgHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
    if (m_barHitHwnd && m_barMode) {
        SetWindowPos(m_barHitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
    if (m_duoHitHwnd) {
        SetWindowPos(m_duoHitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
    if (m_previewHwnd) {
        SetWindowPos(m_previewHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
    if (m_previewHitHwnd && IsWindowVisible(m_previewHitHwnd)) {
        SetWindowPos(m_previewHitHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        if (m_previewHwnd) {
            SetWindowPos(m_previewHwnd, m_previewHitHwnd, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
    }
}


} // namespace lg
