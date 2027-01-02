# 琉光 Vellum

> 开源、免费、纯本地运行的 Windows 10/11 液态玻璃桌面美化套件（**v1.2.0**）。  
> **100% 原生 C++20 + Win32 + Direct2D + DirectComposition + Direct3D 11 + HLSL + C++/WinRT**，零 Electron、零 CEF、零 WebView2、零外部运行库依赖。

![Vellum Live Demo](assets/demo.gif)

---

## 核心特性（v1.2.0）

- **单条悬浮融合胶囊底栏（Unified Capsule Bar）**：
  - 集成开始键（原生开始菜单 + 右键 Win+X 快捷菜单）、固定/运行应用图标（支持 `IVirtualDesktopManager` 当前虚拟桌面隔离、UWP 真进程识别、中键新开实例、>12 应用自动缩放防截断）、内嵌 `Search or open` 搜索胶囊、可选 **CPU/RAM 实时状态迷你胶囊**、内嵌 SMTC 实时媒体控制卡片、**Duo 快捷区**与时钟日期。
  - **自绘液态玻璃日历浮层**：点击底栏右侧时间日期直接展开月历视图（支持上月/本月/下月翻页、今日高亮、直达系统通知中心与控制中心）。
  - **底栏自动隐藏模式**：支持常显 / 贴边自动隐藏 / 智能避让（Intellihide，窗口最大化或覆盖底部时自动收起）。
  - **真实输入法状态同步**与 **100% 原生系统托盘集成**：通过 `IMM32` 同步前台窗口中/英文状态，点击 `^` 零延迟唤起 Windows 原生托盘溢出浮窗。
- **5 套同步主题色板 + 嵌入式 HLSL 液态玻璃折射**：
  - 内置 `Frost`、`Deep Teal`、`Obsidian`、`Warm Sand`、`Clear Glass` 5 套主题，底栏、Dock、启动台、控制中心、设置中心与快捷浮层一键全局同步换肤。
  - `liquid_glass_lens.hlsl` 直接内嵌至可执行文件 `RCDATA` 资源，单文件运行也能呈现完整 Dual-Kawase 模糊 + 曲面法线折射、菲涅尔高光与悬停局部 `Bulge` 透镜，支持 `Ctrl + Shift + G` 实时调参。
- **全功能启动台（`Alt + Space`）**：
  - 覆盖桌面、公用桌面、开始菜单、UWP 商店应用与 **11 条内置系统命令**（关机/重启/睡眠/锁屏/控制中心/设置/回收站/任务管理器等），内置全量 GB2312 拼音与首字母检索 + 使用频次排序。
  - **内置表达式计算器**：输入 `=128*1.5`、`(1920-680)/2`、`2^10`、`sqrt(144)+8` 实时出结果，按回车直接复制。
  - **网页快捷搜索 & 右键菜单**：支持 `g ` / `b ` / `gh ` 快捷检索；右键应用支持管理员运行、打开所在目录与一键固定到 Dock。
- **四边悬浮 Dock（`Win + Insert`）**：
  - 支持底/顶/左/右四边停靠、贴边自动隐藏（含 4 边智能避让与边缘唤醒）、60/120/144/240Hz `DwmFlush()` 波浪放大（上限 2.0x）、拖入 `.exe/.lnk` 固定、多窗口 DWM 实时预览与新消息呼吸提醒。
- **硬件控制中心（Control Center）**：
  - 全局共享音频与亮度控制器：支持音频输出设备切换、**分应用独立音量混音器（`IAudioSessionManager2`）**、多显示器 DDC/CI + 笔记本 WMI 亮度调节、真 **Wi-Fi 扫描与连接**、**WinRT 蓝牙开关**与 **Windows 电源模式切换（节能/平衡/高性能）**。
- **5 款液态玻璃桌面小组件**：
  - **桌面时钟天气**：支持秒针/12小时制持久化、离线天气缓存 + 指数退避重试 + 体感温度。
  - **SMTC 音乐卡片**：专辑取色、双击封面激活播放器、右键解锁音源/重新拉取歌词。
  - **双模双语歌词**：支持 **全屏电影 PV 模式** 与 **桌面底部双行 KTV 字幕模式**、中英双语翻译、时间轴微调（支持全局快捷键）、浏览器音乐网页白名单与缓存管理。
  - **系统监控小组件**（v1.2.0 新增）：实时 CPU 折线图、内存占用、实时网速（上传/下载）与 GPU 显存监控，全屏自动休眠。
  - **便签与番茄钟小组件**（v1.2.0 新增）：液态玻璃便签（支持持久化编辑）+ 25 分钟番茄钟专注计时器。
  - 全部小组件支持多显示器负坐标持久化、缩放/透明度调节、位置锁定与一键重置。
- **原生动态壁纸引擎（含内置 GPU 着色器壁纸）**：
  - 适配 Windows 11 24H2/25H2 Raised Desktop 与经典 `WorkerW`，支持静态图片、Media Foundation 硬件解码视频壁纸以及无需素材的 **内置动态着色器壁纸（极光流光 / 深海琉光）**，支持接入液态玻璃实时折射纹理、全屏/遮挡暂停与电池供电自动暂停。
- **全自定义设置中心与安全可恢复架构**：
  - 全部 8 组全局快捷键支持**任意按键组合实时录制**；配置支持字段级容错加载与事务性导入/导出备份（`.bak`）。
  - 监听 `TaskbarCreated`（Explorer 重启毫秒级自愈）、`WM_WTSSESSION_CHANGE`（锁屏/熄屏冻结渲染）、`DXGI Device Lost`（自动限频重建）；隐藏原生任务栏默认保留工作区并拉起独立外部看门狗子进程，支持 `Vellum.exe --restore-taskbar` 一键急救。
  - **命令行参数**：`--debug-audit`（按需开启 2MB 轮转审计日志）、`--debug-shader-reload`（HLSL 热重载）、`--restore-taskbar`（一键恢复原生任务栏与工作区）。

---

## 本地构建

### 环境要求
- Windows 10 (1903+) 或 Windows 11 x64
- Visual Studio 2022（或 VS 2022 Build Tools）+ Windows 10/11 SDK + CMake 3.22+

### CMake 构建命令

```powershell
# 配置工程
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DVELLUM_BUILD_TESTS=ON

# 编译 Release 单文件便携版（/W4 /WX 零警告 + /MT 静态 CRT）与单元测试
cmake --build build --config Release -- /m /nologo

# 运行原生 C++ 单元测试
ctest --test-dir build -C Release --output-on-failure

# 运行
.\build\Release\Vellum.exe
```

### 一键打包绿色便携发布包

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\pack-release.ps1 -Version 1.2.0
```

产物输出至 `dist\Vellum-v1.2.0-win64-portable.zip` 与 `dist\SHA256SUMS.txt`。

---

## 隐私、网络访问与免责声明

1. **按原样提供（AS IS）**：本项目基于 MIT 协议开源，仅用于 Windows 桌面美化与技术学习交流，不提供任何明示或暗示的担保。使用本项目所产生的一切风险与后果均由使用者自行承担。
2. **系统交互与兼容性**：本软件调用 Windows 原生桌面管理接口（如隐藏/还原原生任务栏、窗口置顶、全局快捷键、`TaskbarTap.dll` 视觉树辅助与桌面壁纸宿主）。如遇异常退出导致任务栏未自动还原，重新运行软件、执行 `Vellum.exe --restore-taskbar` 或重启 `explorer.exe` 即可恢复。
3. **零遥测与完整外联清单**：本软件不含任何遥测、行为统计或账号上传逻辑，仅在用户启用对应功能时发起只读 HTTPS 请求：
   - **在线歌词与双语翻译**（可关闭）：`music.163.com`、`lrclib.net`
   - **桌面时钟天气与城市搜索**（仅启用时钟小组件时）：`api.open-meteo.com`、`nominatim.openstreetmap.org`、`photon.komoot.io`、`ipwho.is`（仅在未手动设定城市时用于首次自动定位）
   - **网易云音乐 `9222` 毫秒进度同步**：默认关闭，仅在用户手动开启时生效且严格校验本地调试页 URL。
4. **商标声明**：文中及界面提及的 Windows、Microsoft 等商标归其各自所有者所有，本项目与微软或任何第三方厂商无官方关联。

---

## 开源协议

本项目基于 [MIT License](LICENSE) 开源。
