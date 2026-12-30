@echo off
rem Build the xinput1_3.dll proxy (x64, release) with VS Build Tools.
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VS=%%i"
if not defined VS (echo VS Build Tools not found & exit /b 1)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
rc /nologo version.rc || exit /b 1
cl /nologo /O2 /MT /EHsc /std:c++17 /W3 /LD /I "%~dp0..\third_party\dlss\include" /I "%~dp0..\third_party\fsr\Kits\FidelityFX" xinput_proxy.cpp camhook.cpp dxhook.cpp xrhook.cpp version.res /Fe:xinput1_3.dll /link /DEF:xinput1_3.def /MAP:xinput1_3.map /LIBPATH:"%~dp0..\third_party\dlss\lib\Windows_x86_64\x64" nvsdk_ngx_s.lib advapi32.lib || exit /b 1
echo BUILD OK
