@echo off
rem Build the FH3 port: GFSDK_Aftermath_Lib_UWP.x64.dll (x64, release) with VS Build Tools.
rem The DLSS / FSR SDKs are FH4VR's (third_party there), not copied.
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VS=%%i"
if not defined VS (echo VS Build Tools not found & exit /b 1)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
set "TP=%~dp0..\..\FH4VR\third_party"
rc /nologo version.rc || exit /b 1
cl /nologo /O2 /MT /EHsc /std:c++17 /W3 /LD /I "%TP%\dlss\include" /I "%TP%\fsr\Kits\FidelityFX" aftermath_proxy.cpp camhook.cpp dxhook.cpp xrhook.cpp version.res /Fe:GFSDK_Aftermath_Lib_UWP.x64.dll /link /DEF:gh3vr.def /MAP:gh3vr.map /LIBPATH:"%TP%\dlss\lib\Windows_x86_64\x64" nvsdk_ngx_s.lib advapi32.lib || exit /b 1
echo BUILD OK
