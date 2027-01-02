@echo off
setlocal
set "ROOT_DIR=%~dp0.."
set "TARGET=%~1"
if "%TARGET%"=="" set "TARGET=Vellum"
set NO_PROXY=
set no_proxy=
set HTTP_PROXY=
set http_proxy=
set HTTPS_PROXY=
set https_proxy=
set ALL_PROXY=
set all_proxy=

set "CMAKE="
for /f "delims=" %%I in ('where cmake 2^>nul') do (
    if not defined CMAKE set "CMAKE=%%I"
)
if not defined CMAKE (
    set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
    if exist "%VSWHERE%" (
        for /f "usebackq delims=" %%P in (`"%VSWHERE%" -latest -products * -property installationPath`) do (
            if exist "%%P\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" (
                set "CMAKE=%%P\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
            )
        )
    )
)
if not defined CMAKE (
    echo [ERROR] cmake.exe not found. Please install CMake or Visual Studio 2022 Build Tools.
    exit /b 1
)
"%CMAKE%" --build "%ROOT_DIR%\build" --config Release --target "%TARGET%"
endlocal
