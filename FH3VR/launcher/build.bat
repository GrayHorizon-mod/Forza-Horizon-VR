@echo off
rem Build "GrayHorizon FH3.exe" (x64, release) with VS Build Tools: the Microsoft Store FH3 launcher.
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VS=%%i"
if not defined VS (echo VS Build Tools not found & exit /b 1)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
rc /nologo gh3launch.rc || exit /b 1
cl /nologo /O2 /MT /EHsc /std:c++17 /W3 gh3launch.cpp gh3launch.res /Fe:"GrayHorizon FH3.exe" /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED || exit /b 1
echo BUILD OK
