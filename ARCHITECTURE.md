# LiquidGlass 架构设计文档（ARCHITECTURE.md）

> 纯原生 C++20 / Win32 / Direct2D / DirectComposition Windows 10/11 液态玻璃桌面美化套件。  
> 核心目标：空闲常驻内存 ≤ 20 MB、空闲 CPU < 0.2%、原生高刷（60/120/144Hz+）硬件加速、单文件零依赖便携 `.exe`。

---

## 1. 总体技术选型与性能预算

| 维度 | 选型与约束 | 说明 |
| :--- | :--- | :--- |
| 语言与标准 | C++20 (`/std:c++20`) | MSVC (VS 2022 BuildTools) + CMake + Windows SDK `10.0.26100.0` |
| 运行库链接 | 静态链接 CRT (`/MT`) | 单文件便携 `.exe`，零外部 VCRedist / DLL 依赖 |
| 编译告警策略 | `/W4 /WX`（第三方头文件 `/external:W0`） | 每次 Release 构建必须 0 错误 0 警告 |
| 渲染管线 | Direct3D 11 + Direct2D 1.1 + DirectComposition + DWM | 全局单设备共享，严禁引入浏览器内核或重型 UI 框架 |
| 事件监听 | `SetWinEventHook` + Win32 消息循环 | 100% 事件驱动，禁止定时轮询 |
| 配置持久化 | `nlohmann/json`（单头文件） | 纯本地 `config.json`（与 `.exe` 同目录） |
| 内存预算 | 空闲 Working Set ≤ 20 MB | 图标 64×64 D2D 位图缓存 + `ComPtr` RAII + 模块关闭即销毁资源 |
| CPU/GPU 预算 | 静止 0% 渲染 / 空闲 CPU < 0.2% | 零空转主循环，动画结束立即停帧；全屏游戏自动休眠 |

---

## 2. 项目目录结构

```text
LiquidGlass/
├── CMakeLists.txt                     # CMake 构建脚本（/MT 静态链接、/W4 /WX、LTCG 优化）
├── ARCHITECTURE.md                    # 本架构设计文档
├── third_party/
│   └── nlohmann/
│       └── json.hpp                   # 单头文件 JSON 库（通过 /external:I 隔离告警）
├── assets/
│   └── app.rc                         # 应用图标、DPI 感知 Manifest（PerMonitorV2）
└── src/
    ├── main.cpp                       # WinMain 入口、单实例互斥体、DPI 初始化、消息循环
    ├── core/
    │   ├── AppContext.h / .cpp        # 全局核心上下文（共享 D3D/D2D/DComp 设备与服务）
    │   ├── GraphicsDevice.h / .cpp    # 单例 GPU 设备管理、SwapChain 创建、Device Lost 恢复
    │   ├── VSyncScheduler.h / .cpp    # 按需 VSync 帧调度器（Idle/Animating/Suspended）
    │   ├── SystemEventMonitor.h / .cpp# SetWinEventHook：全屏/游戏检测、Win+D 防隐藏、窗口切换
    │   ├── ConfigManager.h / .cpp     # config.json 原子读写与默认配置生成
    │   ├── IconCache.h / .cpp         # 快捷方式解析、WIC 缩放（64x64）、D2D 位图缓存
    │   ├── DesktopHelper.h / .cpp     # 一键隐藏/显示桌面图标、开机自启注册表管理
    │   ├── TrayIcon.h / .cpp          # 系统托盘图标与右键菜单（WM_APP_TRAY）
    │   └── IModule.h                  # 可插拔模块基类接口（Init / Shutdown / Suspend / Resume）
    └── modules/
        ├── dock/                      # 【阶段 1 实现】液态玻璃悬浮 Dock
        │   ├── DockModule.h / .cpp    # 模块生命周期、配置同步、应用启动与智能切窗
        │   ├── DockWindow.h / .cpp    # 双层窗口协同（Backdrop + DComp Overlay）、拖放、输入
        │   ├── DockRenderer.h / .cpp  # Direct2D 液态玻璃描边、高光、图标与运行指示点绘制
        │   └── SpringAnimator.h       # 帧率无关临界阻尼弹簧动画（悬停放大/位移动画）
        ├── island/                    # 【后续阶段】灵动岛（C++/WinRT SMTC 原生媒体控制）
        ├── widgets/                   # 【后续阶段】桌面小组件（独立按需加载）
        ├── control_center/            # 【后续阶段】液态玻璃控制中心
        └── wallpaper/                 # 【后续阶段】低占用动态壁纸模块
```

---

## 3. DirectComposition 液态玻璃渲染管线设计

### 3.1 全局共享 GPU 设备（控制显存与 Working Set）

所有模块共用 `GraphicsDevice` 维护的唯一设备链路，避免重复初始化 D3D 驱动上下文（每个独立 D3D11Device 会额外占用约 8–15 MB Working Set）：

```text
ID3D11Device (D3D11_CREATE_DEVICE_BGRA_SUPPORT, FeatureLevel 11_0+)
  └── IDXGIDevice
        ├── ID2D1Factory1 → ID2D1Device → 各模块按需持有 ID2D1DeviceContext
        └── IDCompositionDesktopDevice → 各模块窗口绑定 IDCompositionTarget + Visual
```

- **Device Lost 处理**：每次 `Present()` 返回 `DXGI_ERROR_DEVICE_REMOVED` 或 `DXGI_ERROR_DEVICE_RESET` 时，触发全局 `OnDeviceLost()`：释放所有模块 SwapChain 与 `IconCache` 中的 `ID2D1Bitmap1`，重建底层设备后通知各活动模块重建表面。

### 3.2 液态玻璃三层合成方案（兼顾原生模糊与图标越界放大）

Dock 栏的核心视觉难题在于：**玻璃底座需要圆角胶囊实时模糊，而悬停放大的图标需要向上突破胶囊上边界且不被裁剪**。若单窗口启用系统 Acrylic，整个 HWND 矩形（含上方透明留白区）都会被模糊成大矩形。

因此，Dock 采用 **“双层轻量协同 + 原子同步”** 架构：

```text
┌──────────────────────────────────────────────────────────┐
│  Layer 2: Overlay HWND (顶层前景，宽=胶囊+余量，高=胶囊+放大区)  │
│  Style: WS_POPUP | WS_EX_NOREDIRECTIONBITMAP |           │
│         WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE │
│  渲染:  DirectComposition + DXGI Flip SwapChain (Premul) │
│  内容:  液态玻璃边缘高光描边、顶部折射微光、内阴影、         │
│         64x64 抗锯齿图标（向上越界放大无裁剪）、运行指示点    │
├──────────────────────────────────────────────────────────┤
│  Layer 1: Backdrop HWND (底层背板，尺寸精确等于胶囊本体)     │
│  Style: WS_POPUP | WS_EX_TOOLWINDOW | WS_EX_TOPMOST |    │
│         WS_EX_NOACTIVATE | WS_EX_TRANSPARENT (鼠标穿透)   │
│  效果:  Win10/11 实时背后高斯模糊（0 截屏开销、0 额外显存） │
│         • Win11 22H2+: WCA_ACCENT_POLICY (Acrylic) +     │
│           精确胶囊圆角 Region (CreateRoundRectRgn)        │
│           或 DWMWA_SYSTEMBACKDROP_TYPE (TransientWindow) │
│         • Win10 1903+: WCA_ACCENT_POLICY                 │
│           (ACCENT_ENABLE_ACRYLICBLURBEHIND) + 圆角 Rgn   │
└──────────────────────────────────────────────────────────┘
```

- **原子同步**：当 Dock 胶囊因悬停放大或增删图标发生宽度变化时，使用 `BeginDeferWindowPos(2)` → `DeferWindowPos` → `EndDeferWindowPos` 在同一 DWM 合成帧内同步更新 `Backdrop` 与 `Overlay` 的位置、尺寸与相邻 Z-Order，彻底杜绝拖影和错位。
- **液态玻璃质感细节（Direct2D 前景层叠加）**：
  1. **高透底色层**：根据系统深/浅色主题（监听 `WM_SETTINGCHANGE` 读取 `AppsUseLightTheme`）在胶囊区域叠加低透明渐变底色（深色模式 `rgba(28, 32, 42, 0.28)`，浅色模式 `rgba(255, 255, 255, 0.32)`）。
  2. **液态边缘高光描边**：使用 `ID2D1LinearGradientBrush` 绘制 `1.0 DIP` 圆角描边，顶部边缘高亮（`rgba(255,255,255,0.55)`）过渡至中部（`rgba(255,255,255,0.18)`）与底部微反光（`rgba(255,255,255,0.30)`），呈现玻璃厚度与折射感。
  3. **顶部内高光弧线**：在胶囊上半部叠加微弱径向/线性高光渐变，增强立体液态感。
  4. **图标投影与运行态指示**：图标下方绘制轻量模糊椭圆阴影（预烘焙离屏笔刷，不每帧跑高斯滤镜）及已运行应用的发光小圆点。
- **交换链配置**：
  - 格式：`DXGI_FORMAT_B8G8R8A8_UNORM`
  - Alpha 模式：`DXGI_ALPHA_MODE_PREMULTIPLIED`
  - 交换模式：`DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL`，`BufferCount = 2`
  - `Present(0, 0)` 后立即 `IDCompositionDevice::Commit()`，由 `VSyncScheduler` 统一对齐显示刷新率。

> 注：后续阶段的普通圆角模块（如控制中心、桌面小组件）不需要图标越界，可直接使用单 HWND（`WS_EX_NOREDIRECTIONBITMAP` + DWM Backdrop + DirectComposition）进一步节省句柄。

---

## 4. 按需刷新机制（零空转高刷 VSync 调度）

### 4.1 三态机设计

```text
           交互 / 系统事件触发 RequestFrame()
  ┌──────┐ ─────────────────────────────────► ┌───────────┐
  │ Idle │                                    │ Animating │
  │(0%CPU)│ ◄───────────────────────────────── │ (VSync帧) │
  └──────┘   所有弹簧收敛 (|Δ|<1e-3, |v|<1e-3) └───────────┘
     ▲  │                                           │
     │  │ 全屏/游戏激活                              │ 全屏/游戏激活
     │  ▼                                           ▼
     │  └──────────────► ┌───────────┐ ◄────────────┘
     └────────────────── │ Suspended │
          退出全屏恢复    │ (完全冻结) │
                         └───────────┘
```

### 4.2 实现要点

1. **静止零空转**：`Idle` 状态下不运行任何 `SetTimer`，不启动渲染循环，主线程阻塞在 `GetMessageW()`，`VSyncScheduler` 后台同步线程阻塞在无超时的 `WaitForSingleObject(hWakeEvent, INFINITE)`，CPU 与 GPU 占用严格为 0。
2. **精准 VSync 对齐**：
   - 当输入事件（`WM_MOUSEMOVE`、`WM_MOUSELEAVE`、拖放、配置变更）调用 `RequestFrame()` 时，置位 `isAnimating = true` 并 `SetEvent(hWakeEvent)`。
   - 同步线程被唤醒后，循环执行 `DwmFlush()`（自动锁定当前显示器 60 / 120 / 144 / 240Hz 刷新率），每次返回后通过原子标志去重向主线程投递 `WM_APP_RENDER_FRAME`（防止消息队列堆积）。
   - 主线程收到 `WM_APP_RENDER_FRAME` 后，使用 `QueryPerformanceCounter` 计算真实 `dt`（钳制 `dt <= 0.05s`），推进物理弹簧动画、绘制单帧并 `Commit()`。
3. **帧率无关物理弹簧（`SpringAnimator`）**：
   - 使用半隐式欧拉/解析临界阻尼弹簧更新图标 `scale`（1.0 → 1.45）、`offsetY`（0 → -14 DIP）以及 Dock 动态宽度。
   - 鼠标移动时按高斯距离衰减函数计算相邻图标的连锁放大曲线（类似 macOS / GlassBoard 丝滑波浪感）。
4. **即时停机**：单帧更新后检查所有动画通道是否均满足 `|x - target| < 0.001f && |v| < 0.001f`；若全部收敛，强制吸附至 `target` 绘制最终精确帧，随即清除 `isAnimating`，同步线程自动挂起回 `WaitForSingleObject`。

---

## 5. Win+D（显示桌面）防隐藏与 Z-Order 方案

### 5.1 问题成因
Windows 按下 `Win+D` 时，`explorer.exe` 会将承载桌面图标的 `WorkerW`（含 `SHELLDLL_DefView` 子窗口）提升到顶层并压低普通窗口，常规 `WS_EX_TOPMOST` 悬浮窗常被覆盖或隐藏。

### 5.2 纯事件驱动防隐藏策略（禁止轮询）
1. **窗口样式隔离**：
   - Dock 窗口设置 `WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE`，且 `hwndParent = nullptr`，避免被 `Win+M` / `Win+D` 识别为可最小化的普通应用窗口。
2. **Hook 事件响应**：
   - `SystemEventMonitor` 通过 `SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, ...)` 监听前台切换。
   - 当新的前台窗口类名为 `WorkerW` 或 `Progman`（进一步通过 `FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr)` 确认处于桌面态），且当前未处于 `Suspended` 全屏状态时：
     - 立即通过 `BeginDeferWindowPos` 将 `Overlay` 置于 `HWND_TOPMOST`、`Backdrop` 紧贴其后（`SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE`），确保 Dock 瞬间浮回桌面最前端，不闪烁、不抢焦点。
3. **托盘“隐藏/显示桌面图标”联动**：
   - 定位桌面 `SHELLDLL_DefView` 窗口（遍历 `Progman` 与所有 `WorkerW` 查找含 `SHELLDLL_DefView` 的宿主），向其发送标准命令 `PostMessageW(hDefView, WM_COMMAND, 0x7402, 0)`，与右键桌面“显示桌面图标”原生行为完全一致且无副作用。

---

## 6. 全屏与游戏自动避让/休眠方案

### 6.1 双重事件驱动检测（零轮询）
`SystemEventMonitor` 注册轻量全局 `SetWinEventHook`（`WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS`）：
- `EVENT_SYSTEM_FOREGROUND`：前台窗口切换
- `EVENT_OBJECT_LOCATIONCHANGE`：仅当 `hwnd == GetForegroundWindow() && idObject == OBJID_WINDOW` 时触发（过滤掉无关子控件事件，避免 CPU 抖动）
- `EVENT_SYSTEM_MOVESIZEEND`：窗口缩放/最大化完成

触发后执行两级判定：
1. **系统级判定（首选）**：调用 `SHQueryUserNotificationState(&state)`：
   - 命中 `QUNS_RUNNING_D3D_FULL_SCREEN`、`QUNS_BUSY`、`QUNS_PRESENTATION_MODE` → 判定为全屏/游戏态。
2. **无边框全屏兜底判定**（覆盖无边框窗口化游戏、浏览器 F11 / 全屏视频）：
   - 获取前台 `HWND`，排除桌面窗口（`Progman`、`WorkerW`、`Shell_TrayWnd`）及本进程窗口；
   - 获取 `GetWindowRect(fg)` 与所在显示器的 `MONITORINFO.rcMonitor`；
   - 若前台窗口完全覆盖 `rcMonitor` 且不具备常规 `WS_CAPTION` 边框（或样式含 `WS_POPUP` / 无边界），判定为全屏态。

### 6.2 休眠与唤醒行为
- **进入全屏**：广播 `OnFullscreenChanged(true)` → `VSyncScheduler` 进入 `Suspended` → Dock 隐藏（`ShowWindow(SW_HIDE)`），停止所有动效与鼠标追踪，零 CPU/GPU 占用，绝不抢占游戏焦点。
- **退出全屏**：广播 `OnFullscreenChanged(false)` → Dock 以 `SW_SHOWNOACTIVATE` 恢复显示并执行 150ms 平滑淡入，恢复事件响应。

---

## 7. 内存、句柄与模块化生命周期管理

1. **全量 RAII**：所有 COM/D3D/D2D/DXGI/DComp/WIC 接口一律使用 `Microsoft::WRL::ComPtr<T>`；Win32 `HANDLE` / `HICON` / `HRGN` / `HWINEVENTHOOK` 使用自定义轻量 RAII 封装，杜绝泄漏。
2. **图标 64×64 缓存 (`IconCache`)**：
   - 拖入 `.lnk` 时通过 `IShellLinkW` 解析目标路径、参数与图标位置；
   - 通过 `SHGetFileInfoW` / `SHGetImageList` 获取高分 `HICON`；
   - 立即经由 `IWICImagingFactory` 缩放至 `64×64`（高 DPI 上限 `96×96`）并转为 `ID2D1Bitmap1`，**当场调用 `DestroyIcon(hIcon)`**；
   - 取消固定应用时立即从 `unordered_map` 移除并释放对应 `ComPtr<ID2D1Bitmap1>`。
3. **模块真卸载 (`IModule`)**：
   - 后续的灵动岛、小组件、控制中心、动态壁纸均实现 `IModule` 接口。
   - 用户在配置/菜单关闭某模块时，直接调用 `Shutdown()` 销毁其 `HWND`、SwapChain 与 D2D 资源，绝不“隐藏窗口挂在后台占内存”。

---

## 8. 阶段 1（最小核心原型）交付范围

待本架构文档确认后，阶段 1 将实现以下完整可用原型并通过 Release 0 错误 0 警告构建验证：

1. **CMake + MSVC 工程脚手架**：静态链接 CRT (`/MT`)、Per-Monitor V2 DPI Manifest、单文件 `LiquidGlass.exe` 输出。
2. **液态玻璃悬浮 Dock**：屏幕底部居中、圆角胶囊实时毛玻璃 + 边缘高光描边 + 顶部微光、深浅色主题自适应、支持高 DPI。
3. **高刷丝滑悬停动画**：按需 `VSyncScheduler` + 物理弹簧波浪放大，静止 0% 渲染，动画结束自动休眠。
4. **应用固定、启动与智能切窗**：
   - 支持直接从桌面/资源管理器拖入 `.exe` 或 `.lnk` 固定到 Dock；
   - 点击图标：若进程未运行则启动（`ShellExecuteExW`），若已有对应进程窗口则自动恢复最小化并切换至前台；
   - 图标下方显示运行状态指示点（事件驱动更新）；
   - 右键图标支持“打开新实例 / 取消固定”。
5. **Win+D 防隐藏 & 全屏/游戏自动休眠**：事件驱动实时生效。
6. **系统托盘菜单**：
   - 一键隐藏/显示桌面图标
   - 开机自启（勾选状态同步 `HKCU\...\Run`）
   - 退出程序
7. **JSON 配置持久化**：`config.json` 自动保存固定应用列表、图标基础尺寸与开机自启状态。
