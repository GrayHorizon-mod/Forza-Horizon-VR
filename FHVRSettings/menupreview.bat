@echo off
rem Build and run the headset menu preview: menupreview\*.png (see menupreview.cpp).
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VS=%%i"
if not defined VS (echo VS Build Tools not found & exit /b 1)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
cl /nologo /O2 /MT /EHsc /std:c++17 /W3 /utf-8 menupreview.cpp /Fe:menupreview.exe /Fo:menupreview.obj || exit /b 1
.\menupreview.exe
