cmake_minimum_required(VERSION 3.22)
project(Vellum VERSION 1.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 强制静态链接 MSVC CRT (/MT) 以输出单文件零依赖便携 exe
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

option(VELLUM_BUILD_TESTS "Build Vellum native C++ unit tests" ON)

set(SOURCES
    src/main.cpp
    src/core/AppContext.cpp
    src/core/GraphicsDevice.cpp
    src/core/LiquidGlassLensEffect.cpp
    src/core/BackdropCapture.cpp
    src/core/GlassTunerOverlay.cpp
    src/core/VSyncScheduler.cpp
    src/core/SystemEventMonitor.cpp
    src/core/ConfigManager.cpp
    src/core/IconCache.cpp
    src/core/MediaService.cpp
    src/core/DesktopHelper.cpp
    src/core/TrayIcon.cpp
    src/core/WindowPreviewPopup.cpp
    src/modules/dock/DockModule.cpp
    src/modules/dock/DockWindow.cpp
    src/modules/dock/DockRenderer.cpp
    src/modules/widgets/WidgetBase.cpp
    src/modules/widgets/ClockWidget.cpp
    src/modules/widgets/MusicWidget.cpp
    src/modules/widgets/LyricWidget.cpp
    src/modules/widgets/SystemMonitorWidget.cpp
    src/modules/widgets/NoteWidget.cpp
    src/modules/widgets/WidgetManager.cpp
    src/modules/control_center/AudioController.cpp
    src/modules/control_center/BrightnessController.cpp
    src/modules/control_center/NetworkHelper.cpp
    src/modules/control_center/ControlCenterModule.cpp
    src/modules/launcher/AppIndex.cpp
    src/modules/launcher/LauncherModule.cpp
    src/modules/statusbar/StatusBarModule.cpp
    src/modules/statusbar/StatusBarAppTracker.cpp
    src/modules/statusbar/StatusBarTrayBridge.cpp
    src/modules/statusbar/StatusBarRenderer.cpp
    src/modules/statusbar/StatusBarDuoPopup.cpp
    src/modules/wallpaper/WallpaperModule.cpp
    src/modules/settings/SettingsWindow.cpp
    assets/app.rc
)

add_executable(Vellum WIN32 ${SOURCES})
set_target_properties(Vellum PROPERTIES OUTPUT_NAME "Vellum")

target_include_directories(Vellum PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

# 第三方头文件以 /external:I 隔离编译告警
target_include_directories(Vellum SYSTEM PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
)

target_compile_definitions(Vellum PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    WINVER=0x0A00
    _WIN32_WINNT=0x0A00
)

if(MSVC)
    target_compile_options(Vellum PRIVATE
        /W4
        /WX
        /permissive-
        /utf-8
        /EHsc
        /await:strict
        /external:anglebrackets
        /external:W0
        $<$<CONFIG:Release>:/O2 /Oi /GL /Gy /Gw /Zi>
    )
    target_link_options(Vellum PRIVATE
        /MANIFEST:NO
        $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF /DEBUG:FULL>
    )
endif()

target_link_libraries(Vellum PRIVATE
    d3d11
    d3dcompiler
    dxgi
    dxguid
    d2d1
    dwrite
    dcomp
    dwmapi
    dxva2
    wlanapi
    winhttp
    crypt32
    ws2_32
    secur32
    mfplat
    mfuuid
    wtsapi32
    comdlg32
    oleaut32
    windowscodecs
    windowsapp
    shell32
    ole32
    shlwapi
    uxtheme
    user32
    gdi32
    advapi32
    comctl32
    psapi
    propsys
    wbemuuid
    imm32
    iphlpapi
    powrprof
    shcore
)

# 原生 Windows 11 任务栏 XAML 透明桥接 DLL（官方 InitializeXamlDiagnosticsEx 协议，零挂钩、退出自动还原）
add_library(TaskbarTap SHARED
    src/modules/statusbar/TaskbarTap.cpp
    src/modules/statusbar/TaskbarTap.def
)

target_compile_definitions(TaskbarTap PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    WINVER=0x0A00
    _WIN32_WINNT=0x0A00
)

if(MSVC)
    target_compile_options(TaskbarTap PRIVATE
        /W4
        /WX
        /permissive-
        /utf-8
        /EHsc
        /external:anglebrackets
        /external:W0
        $<$<CONFIG:Release>:/O2 /Oi /GL /Gy /Gw /Zi>
    )
    target_link_options(TaskbarTap PRIVATE
        $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF /DEBUG:FULL>
    )
endif()

target_link_libraries(TaskbarTap PRIVATE
    windowsapp
    shell32
    ole32
    oleaut32
    uuid
    user32
    dwmapi
)

if(VELLUM_BUILD_TESTS)
    enable_testing()
    add_executable(VellumTests
        tests/vellum_unit_tests.cpp
        src/core/ConfigManager.cpp
        src/core/IconCache.cpp
        src/modules/launcher/AppIndex.cpp
    )
    target_include_directories(VellumTests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )
    target_include_directories(VellumTests SYSTEM PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
    )
    target_compile_definitions(VellumTests PRIVATE
        UNICODE
        _UNICODE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        WINVER=0x0A00
        _WIN32_WINNT=0x0A00
    )
    if(MSVC)
        target_compile_options(VellumTests PRIVATE
            /W4
            /WX
            /permissive-
            /utf-8
            /EHsc
            /external:anglebrackets
            /external:W0
        )
    endif()
    target_link_libraries(VellumTests PRIVATE
        shlwapi
        shell32
        ole32
        oleaut32
        user32
        gdi32
        comctl32
        propsys
        d2d1
        windowscodecs
    )
    add_test(NAME VellumCoreUnitTests COMMAND VellumTests)
endif()
