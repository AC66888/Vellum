# 琉光 Vellum 架构设计文档（ARCHITECTURE.md — v1.2.0）

> 纯原生 C++20 / Win32 / Direct3D 11 / Direct2D 1.1 / DirectComposition / HLSL / C++/WinRT Windows 10/11 液态玻璃桌面套件。  
> 核心目标：静态单文件零运行库依赖（`/MT`）、`/W4 /WX` 零告警、静止态 0% 渲染空转、资源可自愈与系统级任务栏安全兜底。

---

## 1. 总体技术栈与性能约束

| 维度 | 选型与约束 | 说明 |
| :--- | :--- | :--- |
| 语言与编译器 | C++20 (`/std:c++20`) | MSVC (VS 2022) + CMake 3.22+ + Windows 10/11 SDK |
| 运行库与发布 | `/MT` + `/LTCG` + `/Zi /DEBUG:FULL` | 零 VCRedist 依赖；Release 保留独立 `.pdb` 便于崩溃诊断 |
| 告警策略 | `/W4 /WX /permissive-`（第三方 `/external:W0`） | Release 构建与原生单元测试强制 0 错误 0 警告 |
| 图形渲染管线 | D3D11 (多线程保护) + D2D 1.1 + DirectComposition + HLSL | 全局单 GPU 设备共享，支持动态壁纸帧注入折射链路与 Device Lost 限频重建 |
| 并发模型 | 共享低优先级 `WorkerPool`（6 线程，MTA COM，队列上限 384） | 禁止 UI 线程阻塞与 `.detach()` 悬垂线程；退出前排空所有后台任务 |
| 配置与数据 | `nlohmann/json` (`schemaVersion = 2`) | 字段级容错加载、原子落盘、事务性导入（`.bak`）、便携/只读目录自适应 (`AppPaths`) |

---

## 2. 项目目录结构

```text
Vellum/
├── CMakeLists.txt                           # CMake 工程（Vellum / TaskbarTap / VellumTests）
├── assets/
│   ├── app.rc                               # 版本元数据 (1.2.0.0) + 图标 + 嵌入式 RCDATA(201) HLSL
│   └── app.manifest                         # PerMonitorV2 DPI + longPathAware + Win10/11 兼容清单
├── shaders/
│   └── liquid_glass_lens.hlsl               # Dual-Kawase 模糊 + 曲面法线折射 + Bulge 透镜着色器
├── scripts/
│   ├── pack-release.ps1                     # 一键构建、CTest、绿色便携打包 + SHA256SUMS.txt
│   └── build-clean.cmd                      # 动态定位 vswhere/cmake 快捷编译脚本
├── tests/
│   └── vellum_unit_tests.cpp                # 原生 C++ 单元测试套件（配置/计算器/热键/LRC/缓存/线程池）
└── src/
    ├── main.cpp                             # WinMain、单实例互斥、看门狗子进程、崩溃急救钩子、消息循环
    ├── core/
    │   ├── AppContext.h / .cpp              # 全局上下文：GPU/音视频/亮度控制器、8 槽热键、会话/电源/Explorer 自愈
    │   ├── AppPaths.h                       # 长路径 exe 目录解析、缓存可写探测、便携/%LOCALAPPDATA% 自动路由
    │   ├── ConfigManager.h / .cpp           # schemaVersion=2 字段级容错序列化与事务性导入
    │   ├── GraphicsDevice.h / .cpp          # 单例 D3D11/D2D/DComp 设备、ID3D10Multithread、壁纸折射帧同步
    │   ├── LiquidGlassLensEffect.h / .cpp   # HLSL 液态玻璃管线（外部文件 → RCDATA(201) 全量内嵌回退）
    │   ├── BackdropCapture.h / .cpp         # 壁纸 + 底层窗口 WGC 异步抓取合成
    │   ├── GlassTunerOverlay.h / .cpp       # Ctrl+Shift+G 实时液态玻璃光学参数调参面板
    │   ├── VSyncScheduler.h / .cpp          # Idle / Animating / Suspended 按需高刷 DwmFlush 调度
    │   ├── SystemEventMonitor.h / .cpp      # 全屏/游戏/UWP 判定、按需 WH_KEYBOARD_LL、截图窗 Z 序退让
    │   ├── DesktopHelper.h / .cpp           # 任务栏隐藏/工作区安全边距、多屏同步、开机自启与看门狗急救
    │   ├── MediaService.h / .cpp            # WinRT SMTC 会话、本地 QPC 时间线、双语歌词匹配与缓存治理
    │   ├── IconCache.h / .cpp               # 多尺寸隔离 (targetSize) + 256 项 LRU 图标位图缓存
    │   ├── WindowPreviewPopup.h / .cpp      # DWM 缩略图预览、LivePeek、跨进程安全窗口激活与最小化
    │   ├── TrayIcon.h / .cpp                # 托盘图标、Explorer 重启重建与模块快捷开关菜单
    │   ├── WorkerPool.h                     # 共享受控 MTA 后台线程池
    │   ├── HotkeyUtils.h / LrcParser.h      # 纯逻辑热键解析器与增强 LRC/双语解析器（供单测复用）
    │   └── ThemePalette.h / IModule.h       # 5 套统一主题色板与模块化生命周期接口
    └── modules/
        ├── statusbar/                       # 融合胶囊底栏、应用跟踪、Duo 快捷浮层/日历、TaskbarTap.dll
        ├── dock/                            # 四边悬浮 Dock、智能避让、弹簧波浪放大与 D2D 渲染
        ├── launcher/                        # 应用/UWP/系统命令索引、GB2312 拼音、内置计算器与启动台 UI
        ├── control_center/                  # 共享音频/分应用混音、多屏亮度、Wi-Fi/蓝牙/电源模式控制中心
        ├── settings/                        # 5 主题设置中心（8 槽热键录制、全配置控制项、事务导入导出）
        ├── widgets/                         # WidgetBase + Clock / Music / Lyric(双模) / SysMonitor / Note + Manager
        └── wallpaper/                       # Win11 24H2/经典 WorkerW 壁纸宿主、MF 视频与内置 GPU 着色器壁纸
```

---

## 3. 核心架构设计要点

### 3.1 渲染与点击穿透模型
- **纯 DComp 渲染窗 + 精确裁剪碰撞窗分离**：所有纯渲染窗强制携带 `WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE`，绝不调用 `SetLayeredWindowAttributes` / `UpdateLayeredWindow`，确保跨进程透明区域真点击穿透。
- **单 GPU 设备 + 多线程保护**：`GraphicsDevice` 开启 `ID3D10Multithread::SetMultithreadProtected(TRUE)`，供主线程渲染、`BackdropCapture` WGC 抓取与 `WallpaperModule` 硬件解码/动态着色器帧安全共享。
- **嵌入式 HLSL 回退**：`assets/app.rc` 将 `shaders/liquid_glass_lens.hlsl` 打包为 `RCDATA(201)`；外部 `shaders/` 缺失时无缝加载内嵌完整着色器。

### 3.2 生命周期自愈机制
1. **Explorer 重启自愈**：监听 `RegisterWindowMessageW(L"TaskbarCreated")`，自动重建托盘图标、重绑壁纸桌面宿主、重新同步原生任务栏隐藏状态与底栏工作区。
2. **锁屏/熄屏/电池电源响应**：监听 `WM_WTSSESSION_CHANGE` 与 `WM_POWERBROADCAST`，锁屏/熄屏时彻底挂起 `VSyncScheduler` 与高耗模块；电池供电时可自动暂停动态壁纸视频/着色器渲染。
3. **DXGI Device Lost 恢复**：`AppContext::HandleDeviceLost()` 带重入保护与 `500ms` 限频定时器重建设备，全量通知模块释放并重建 SwapChain、D2D 位图与图标缓存。
4. **任务栏零卡死兜底**：隐藏主屏任务栏仅使用 `WS_EX_LAYERED + Alpha=0 + ShowWindowAsync(SW_HIDE)`，并拉起独立看门狗子进程；崩溃或进程异常终止时在毫秒级恢复原生任务栏与桌面工作区。
