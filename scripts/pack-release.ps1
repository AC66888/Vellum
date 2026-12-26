param(
    [string]$Version = "1.1.0",
    [switch]$CleanBuild
)

$ErrorActionPreference = "Stop"

$RootDir = Split-Path -Parent $PSScriptRoot
$BuildDir = Join-Path $RootDir "build"
$DistDir = Join-Path $RootDir "dist"
$StageDir = Join-Path $DistDir "Vellum-v$Version-win64-portable"
$ZipPath = "$StageDir.zip"

$CmakeExe = (Get-Command cmake -ErrorAction SilentlyContinue).Source
if (-not $CmakeExe) {
    $VsCmake = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
    if (Test-Path $VsCmake) {
        $CmakeExe = $VsCmake
    } else {
        throw "未找到 cmake.exe，请安装 CMake 或 Visual Studio 2022 Build Tools。"
    }
}

Write-Host "[1/5] 优雅退出运行中的 Vellum / LiquidGlass 实例并保障原生任务栏恢复..." -ForegroundColor Cyan
$running = Get-Process Vellum,LiquidGlass -ErrorAction SilentlyContinue
if ($running) {
    foreach ($p in $running) {
        try { $null = $p.CloseMainWindow() } catch {}
    }
    Start-Sleep -Milliseconds 600
    $still = Get-Process Vellum,LiquidGlass -ErrorAction SilentlyContinue
    if ($still) {
        $still | Stop-Process -Force -ErrorAction SilentlyContinue
    }
    $existingExe = Join-Path $BuildDir "Release\Vellum.exe"
    if (Test-Path $existingExe) {
        Start-Process -FilePath $existingExe -ArgumentList "--restore-taskbar" -WindowStyle Hidden -Wait
    }
}

if ($CleanBuild -and (Test-Path $BuildDir)) {
    Remove-Item -Path $BuildDir -Recurse -Force
}

Write-Host "[2/5] 配置并构建 Release x64（静态链接 /MT + /W4 /WX）..." -ForegroundColor Cyan
& $CmakeExe -S $RootDir -B $BuildDir -G "Visual Studio 17 2022" -A x64 -DVELLUM_BUILD_TESTS=ON
if ($LASTEXITCODE -ne 0) { throw "CMake 配置失败。" }

& $CmakeExe --build $BuildDir --config Release -- /m /nologo
if ($LASTEXITCODE -ne 0) { throw "Release 编译失败。" }

Write-Host "[3/5] 运行原生单元测试（CTest）..." -ForegroundColor Cyan
$CtestExe = Join-Path (Split-Path -Parent $CmakeExe) "ctest.exe"
& $CtestExe --test-dir $BuildDir -C Release --output-on-failure
if ($LASTEXITCODE -ne 0) { throw "单元测试未通过。" }

$ExePath = Join-Path $BuildDir "Release\Vellum.exe"
if (-not (Test-Path $ExePath)) {
    throw "未找到编译产物：$ExePath"
}

Write-Host "[4/5] 组装干净绿色便携发布目录..." -ForegroundColor Cyan
if (Test-Path $StageDir) { Remove-Item -Path $StageDir -Recurse -Force }
if (Test-Path $ZipPath) { Remove-Item -Path $ZipPath -Force }
New-Item -ItemType Directory -Force -Path $StageDir | Out-Null

Copy-Item -Path $ExePath -Destination (Join-Path $StageDir "Vellum.exe") -Force
$TapDllPath = Join-Path $BuildDir "Release\TaskbarTap.dll"
if (Test-Path $TapDllPath) {
    Copy-Item -Path $TapDllPath -Destination (Join-Path $StageDir "TaskbarTap.dll") -Force
}
Copy-Item -Path (Join-Path $RootDir "README.md") -Destination (Join-Path $StageDir "README.md") -Force
Copy-Item -Path (Join-Path $RootDir "LICENSE") -Destination (Join-Path $StageDir "LICENSE") -Force
if (Test-Path (Join-Path $RootDir "glass_profile.json")) {
    Copy-Item -Path (Join-Path $RootDir "glass_profile.json") -Destination (Join-Path $StageDir "glass_profile.json") -Force
    Copy-Item -Path (Join-Path $RootDir "glass_profile.json") -Destination (Join-Path $BuildDir "Release\glass_profile.json") -Force
}
if (Test-Path (Join-Path $RootDir "shaders")) {
    Copy-Item -Path (Join-Path $RootDir "shaders") -Destination (Join-Path $StageDir "shaders") -Recurse -Force
    Copy-Item -Path (Join-Path $RootDir "shaders") -Destination (Join-Path $BuildDir "Release\shaders") -Recurse -Force
}
# 绿色便携模式标记文件（存在时优先写入同目录，只读安装目录自动回退 %LOCALAPPDATA%\Vellum）
[System.IO.File]::WriteAllText((Join-Path $StageDir "portable.flag"), "portable=1`n", [System.Text.UTF8Encoding]::new($false))

$DefaultConfig = @'
{
  "dockEnabled": true,
  "statusBarEnabled": true,
  "hideSystemTaskbar": true,
  "reserveBarWorkArea": true,
  "hideSecondaryTaskbars": false,
  "unifiedBarMode": true,
  "themePreset": "obsidian",
  "bulgeEffect": true,
  "excludeFromCapture": false,
  "winKeyLucentFirst": false,
  "enableNcmCdpSync": false,
  "hotkeyLauncher": "alt+space",
  "hotkeyDock": "win+insert",
  "hotkeyGlassTuner": "ctrl+shift+g",
  "dockOpacity": 1.0,
  "dockCornerRadius": 24.0,
  "iconSize": 48.0,
  "maxScale": 1.45,
  "bottomMargin": 12,
  "autoStart": false,
  "dock_pinned_apps": [
    { "name": "File Explorer", "path": "C:\\Windows\\explorer.exe", "args": "", "iconPath": "", "iconIndex": 0 },
    { "name": "Notepad", "path": "C:\\Windows\\System32\\notepad.exe", "args": "", "iconPath": "", "iconIndex": 0 },
    { "name": "Calculator", "path": "C:\\Windows\\System32\\calc.exe", "args": "", "iconPath": "", "iconIndex": 0 }
  ],
  "widgets": {
    "clock": { "enabled": true, "locked": false, "x": -1, "y": -1 },
    "music": { "enabled": true, "locked": false, "x": -1, "y": -1 },
    "lyric": { "enabled": false, "locked": false, "x": -1, "y": -1 }
  },
  "wallpaper": {
    "enabled": false,
    "path": "",
    "fitMode": 0,
    "volume": 0.0
  }
}
'@
[System.IO.File]::WriteAllText((Join-Path $StageDir "config.json"), $DefaultConfig, [System.Text.UTF8Encoding]::new($false))

Write-Host "[5/5] 压缩便携发布包..." -ForegroundColor Cyan
Compress-Archive -Path "$StageDir\*" -DestinationPath $ZipPath -CompressionLevel Optimal

$ExeSizeKB = [math]::Round((Get-Item $ExePath).Length / 1KB, 1)
$ZipSizeKB = [math]::Round((Get-Item $ZipPath).Length / 1KB, 1)
Write-Host "打包完成！" -ForegroundColor Green
Write-Host "  EXE : $ExePath ($ExeSizeKB KB)"
Write-Host "  ZIP : $ZipPath ($ZipSizeKB KB)"
