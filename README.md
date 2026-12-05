# LiquidGlass

> 开源、免费、纯本地运行的 Windows 10/11 液态玻璃桌面美化套件。  
> **100% 原生 C++20 + Win32 + Direct2D + DirectComposition + Direct3D 11 + C++/WinRT**，零 Electron、零 CEF、零 WebView2、零外部运行库依赖。

---

## 核心特性

- **液态玻璃悬浮 Dock**：底层原生 DWM Acrylic 实时模糊 + 顶层 DirectComposition 1px 渐变高光描边与顶部折射微光；支持 60/120/144/240Hz `DwmFlush()` 波浪悬停放大、拖入 `.exe/.lnk` 固定、智能启动/切窗、运行状态指示点、`Win+D` 防隐藏。
- **桌面小组件系统（时钟 / SMTC 音乐）**：停驻在桌面壁纸之上、普通应用窗口之下；左键拖拽 + 18px 边缘磁吸对齐；时钟整秒精准对齐定时器；音乐小组件与灵动岛共享全局 `MediaService`（原生 C++/WinRT SMTC 事件订阅，零轮询）。
- **顶部液态玻璃灵动岛（Dynamic Island）**：收起/展开阻尼弹簧丝滑变形；自动检测笔记本电池（台式机自动隐藏）；默认 `WS_EX_NOACTIVATE` 绝不抢占前台输入焦点；内置**音乐控制**、**剪贴板历史（30 条持久化）**、**随手记/待办**三页签。
- **快捷控制中心**：原生 Core Audio 主音量/静音/默认输出设备一键切换、后台线程异步防抖 DDC/CI 亮度调节、原生 `wlanapi` Wi-Fi 状态与蓝牙设置快捷入口；关闭即销毁窗口与显存。
- **极速应用搜索（`Alt + Space`）**：仅索引开始菜单与桌面快捷方式，`ReadDirectoryChangesW` 增量监听；支持英文模糊与内置 GB2312 拼音首字母检索；图标按可见行懒加载，关闭即回收。
- **纯原生静态 & 硬件解码动态壁纸引擎**：挂载 `Progman/WorkerW` 底层；支持 JPG/PNG/BMP/WebP 静态壁纸及 Windows 原生 Media Foundation（`IMFMediaEngine` + `IMFDXGIDeviceManager`）D3D11 硬件解码 MP4/WEBM 视频壁纸；全屏、游戏、窗口最大化遮挡桌面、锁屏/息屏自动暂停解码，GPU 归零。
- **按需液态玻璃设置中心**：集中开关所有模块、实时调节 Dock 透明度/圆角/图标大小/悬停倍率、壁纸切换与还原、一键导出/导入 `config.json` 预设；关闭即销毁。

---

## 零 WebView2 极致性能架构亮点

1. **零空转渲染**：无常驻 60fps 主循环。静止状态下主线程阻塞在 `GetMessageW()`，仅在交互或动画期间按需唤醒 `DwmFlush()`，弹簧收敛后立即停帧并执行 `IDXGIDevice3::Trim()` + 冷页回收。
2. **全局单设备共享**：全套模块共用单一 `ID3D11Device` / `ID2D1Device` / `IDCompositionDesktopDevice` / `IDWriteFactory` / `MediaService`，避免多上下文重复吃显存。
3. **模块真卸载**：关闭任意模块（Dock、小组件、灵动岛、控制中心、搜索面板、壁纸引擎、设置中心）时直接销毁 `HWND`、SwapChain、COM 回调并回收内存，绝不挂在后台占句柄。
4. **全屏与游戏自动休眠**：基于 `SetWinEventHook` + `SHQueryUserNotificationState` + 无边框全屏检测，游戏/全屏视频时自动冻结全部动效与视频壁纸。

---

## 实测资源占用（Release x64 静态链接单文件）

| 场景 | 可执行体积 | 空闲常驻内存（Working Set） | 空闲 CPU（3 秒采样） |
| :--- | :--- | :--- | :--- |
| 阶段 1：仅 Dock | 449.5 KB | 0.17 MB | 0.00% (`0 ms`) |
| 阶段 2：Dock + 时钟 + 音乐小组件 | 544.0 KB | 5.95 MB | 0.00% (`0 ms`) |
| 阶段 3：Dock + 双小组件 + 灵动岛 | 602.5 KB | 0.55 MB | 0.00% (`0 ms`) |
| 阶段 4：全套 + 控制中心 + 极速搜索 | 686.5 KB | 0.23 MB | 0.00% (`0 ms`) |
| 阶段 5（v1.0.0 完整版，壁纸按需开启） | 725.5 KB（ZIP 338.2 KB） | 0.24 MB | 0.00% (`0 ms`) |

> 注：以上数据在 Windows 10/11 x64 Release 静态链接 `/MT` 实机测得；启用 1080p/4K 硬件解码视频壁纸时仅在桌面可见期间消耗少量 GPU Video Decode，窗口最大化或全屏游戏时自动暂停归零。

---

## 本地构建

### 环境要求
- Windows 10 (1903+) 或 Windows 11 x64
- Visual Studio 2022（或 VS 2022 Build Tools）+ Windows 10/11 SDK + CMake 3.22+

### CMake 构建命令

```powershell
# 配置工程
cmake -S . -B build -G "Visual Studio 17 2022" -A x64

# 编译 Release 单文件便携版（0 警告 /W4 /WX + /MT 静态 CRT）
cmake --build build --config Release -- /m /nologo

# 运行
.\build\Release\LiquidGlass.exe
```

### 一键打包绿色发布包

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\pack-release.ps1
```

产物输出至 `dist\LiquidGlass-v1.0.0-win64-portable.zip`。

---

## 开源协议

本项目基于 [MIT License](LICENSE) 开源。
