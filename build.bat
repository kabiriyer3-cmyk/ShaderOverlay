@echo off
setlocal
cd /d "%~dp0"

where cl >nul 2>nul
if %errorlevel%==0 goto build

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto novs
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR goto novs
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul
where cl >nul 2>nul
if %errorlevel%==0 goto build
goto novs

:build
cl /nologo /O2 /EHsc /std:c++17 /DUNICODE /D_UNICODE ShaderOverlay.cpp /Fe:ShaderOverlay.exe /link /SUBSYSTEM:WINDOWS d3d11.lib dxgi.lib d3dcompiler.lib d2d1.lib dwrite.lib gdiplus.lib shell32.lib user32.lib gdi32.lib dwmapi.lib ws2_32.lib ole32.lib oleaut32.lib uuid.lib uiautomationcore.lib runtimeobject.lib
set "RC=%errorlevel%"
if %RC%==0 (echo. & echo Built ShaderOverlay.exe) else (echo. & echo Build FAILED, copy the errors above and send them to me)
if not defined GITHUB_ACTIONS pause
exit /b %RC%

:novs
echo.
echo Visual Studio C++ compiler not found.
echo Install "Build Tools for Visual Studio 2022" from https://visualstudio.microsoft.com/downloads/
echo and tick "Desktop development with C++". Then run build.bat again.
if not defined GITHUB_ACTIONS pause
exit /b 1
