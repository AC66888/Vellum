# 琉光 Vellum

> 开源、免费、纯本地运行的 Windows 10/11 液态玻璃桌面美化套件。  
> **100% 原生 C++20 + Win32 + Direct2D + DirectComposition + Direct3D 11 + HLSL + C++/WinRT**，零 Electron、零 CEF、零 WebView2、零外部运行库依赖。

![Vellum Live Demo](assets/demo.gif)

---

## 核心特性

- **单条悬浮融合胶囊底栏（Unified Capsule Bar）**：
  - 集成开始键（原生 Windows 开始菜单，与启动台零冲突）、固定/运行应用图标、内嵌 `Search or open` 搜索胶囊、内嵌 SMTC 实时媒体控制卡片（专辑封面 + 切歌/播放暂停）、**Duo 三阶段几何形变快捷区**与时钟日期。
  - **Duo 动态展开/收起**：平时收起为紧凑开环徽标，点击丝滑弹簧展开为 6 槽快捷列（原生系统托盘溢出 `^`、中/英输入法、屏幕亮度、系统音量、Wi-Fi 网络、电池），悬停滚轮可直接调节音量，离开自动收起。
  - **窄屏 / 多应用自适应布局**：应用过多或窄屏时自动收窄/隐藏搜索与媒体段，确保应用区、Duo 与时钟永不被裁切。
  - **100% 原生系统托盘集成**：点击 `^` 零延迟唤起 Windows 原生托盘溢出浮窗并精准对齐到按钮正上方，完整兼容所有第三方软件的左右键与双击菜单。
- **5 套同步主题色板 + HLSL 液态玻璃折射**：
  - 内置 `Frost`、`Deep Teal`、`Obsidian`、`Warm Sand`、`Clear Glass` 5 套主题，底栏、启动台与快捷浮层一键全局同步换肤。
  - 底层 GPU Dual-Kawase 模糊 + HLSL 曲面法线折射、菲涅尔高光与鼠标悬停局部 `Bulge` 凸起透镜，支持 `Ctrl + Shift + G` 实时调参。
- **统一启动台与快捷中控面板（`Alt + Space` / `Search or open`）**：
  - 异步索引应用与中文拼音/首字母模糊搜索，支持拖拽排序与分页。
  - 底部集成双列快捷开关（`Clear mode`、`Bulge effect`、`Unified bar`、`Visible in captures` 录屏隐藏、Wi-Fi/蓝牙、Windows 设置）、5 色主题圆点条、锁屏与设置中心入口。
- **独立液态玻璃悬浮 Dock（`Win + Insert` 随时开关）**：
  - 60/120/144/240Hz `DwmFlush()` 波浪悬停放大、拖入 `.exe/.lnk` 固定、多窗口 DWM 实时画面预览、新消息呼吸提醒。
- **桌面小组件与原生动态壁纸**：
  - 时钟、SMTC 音乐与歌词桌面小组件；原生 Media Foundation D3D11 硬件解码静态/视频壁纸。
- **极致性能与游戏无打扰**：
  - 空闲零空转渲染（静止状态主线程阻塞在 `GetMessageW()`，空闲常驻内存约 `30 MB`，`0%` CPU）；全屏/游戏自动隐藏并休眠；跨进程真点击穿透（`WS_EX_NOREDIRECTIONBITMAP` + 渲染/碰撞双窗分离）；退出/异常自动恢复原生任务栏。

---

## 本地构建

### 环境要求
- Windows 10 (1903+) 或 Windows 11 x64
- Visual Studio 2022（或 VS 2022 Build Tools）+ Windows 10/11 SDK + CMake 3.22+

### CMake 构建命令

```powershell
# 配置工程
cmake -S . -B build -G "Visual Studio 17 2022" -A x64

# 编译 Release 单文件便携版（/W4 /WX 零警告 + /MT 静态 CRT）
cmake --build build --config Release -- /m /nologo

# 运行
.\build\Release\Vellum.exe
```

### 一键打包绿色便携发布包

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\pack-release.ps1
```

产物输出至 `dist\Vellum-v1.0.0-win64-portable.zip`。

---

## 免责声明（Disclaimer）

1. **按原样提供（AS IS）**：本项目基于 MIT 协议开源，仅用于 Windows 桌面美化与技术学习交流，不提供任何明示或暗示的担保（包括但不限于适销性、特定用途适用性及无缺陷保证）。使用本项目所产生的一切风险与后果均由使用者自行承担，作者不对任何直接或间接损失负责。
2. **系统交互与兼容性**：本软件会调用 Windows 原生桌面管理接口（如隐藏/还原原生任务栏、窗口置顶、全局键盘/鼠标钩子及 `TaskbarTap.dll` 视觉树辅助），不同 Windows 版本、显卡驱动、杀毒软件或全屏游戏反作弊程序可能存在兼容性差异或误报；如遇异常退出导致任务栏未自动还原，重新运行软件或重启 `explorer.exe` 即可恢复。
3. **隐私与安全**：本软件完全纯本地运行，不含任何遥测、统计或后台上传逻辑；如从第三方非官方渠道下载二进制文件，请自行核验安全性，建议优先使用官方 GitHub Release 或自行从源码编译。
4. **商标声明**：文中及界面提及的 Windows、Microsoft 等商标归其各自所有者所有，本项目与微软或任何第三方软件厂商无官方关联。

---

## 开源协议

本项目基于 [MIT License](LICENSE) 开源。
