@echo off
rem Build "GrayHorizon Settings.exe" (x64, release) with VS Build Tools: the settings window for the FH4 / FH5 / FH6 VR mods.
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VS=%%i"
if not defined VS (echo VS Build Tools not found & exit /b 1)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
rc /nologo fhvr_settings.rc || exit /b 1
rem /MANIFEST:EMBED: the common-controls manifest inside the exe. Without it the linker wrote it as a separate
rem file that only this folder had, so in the game folders the window got the old Windows controls (2026-10-24).
cl /nologo /O2 /MT /EHsc /std:c++20 /W3 fhvr_settings.cpp ghupdate.cpp fhvr_settings.res /Fe:"GrayHorizon Settings.exe" /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED /DEPENDENTLOADFLAG:0x800 user32.lib gdi32.lib || exit /b 1
echo BUILD OK
