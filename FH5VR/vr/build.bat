@echo off
rem Build the FH5 VR xinput1_3.dll proxy (x64, release) with VS Build Tools.
rem DLSS / FSR SDKs are shared with the FH4 project.
setlocal
set "TP=%~dp0..\..\FH4VR\third_party"
set "MH=%~dp0..\third_party\minhook"
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VS=%%i"
if not defined VS (echo VS Build Tools not found & exit /b 1)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
rc /nologo version.rc || exit /b 1
cl /nologo /O2 /MT /EHsc /std:c++17 /W3 /LD /I "%TP%\dlss\include" /I "%TP%\fsr\Kits\FidelityFX" xinput_proxy.cpp camhook.cpp dxhook.cpp xrhook.cpp filewatch.cpp version.res /Fe:xinput1_3.dll /link /DEF:xinput1_3.def /MAP:xinput1_3.map /LIBPATH:"%TP%\dlss\lib\Windows_x86_64\x64" nvsdk_ngx_s.lib advapi32.lib || exit /b 1
echo BUILD OK
