@echo off
rem Build MovPlayThumb.dll (speed: /O2) and MovPlay.exe (size: /O1 /GL; the heavy work is ffmpeg) with unused code removed (/Gy /Gw /OPT:REF /OPT:ICF), and make the distribution folder (ffmpeg comes from ..\ffmpeg, built by build-ffmpeg.sh) (..\dist\MovPlaySetup.exe).
rem Needs Visual Studio Build Tools with C++.
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo Visual Studio C++ not found & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0"
cl /nologo /O2 /Gy /Gw /EHsc /MT /utf-8 /I"%USERPROFILE%\movplay-build\ffmpeg-work\install\include" /LD MovPlayThumb.cpp /Fo%TEMP%\ /link /OPT:REF /OPT:ICF /DEF:MovPlayThumb.def /OUT:..\MovPlayThumb.dll /IMPLIB:%TEMP%\MovPlayThumb.lib
if errorlevel 1 exit /b 1
del /q "%TEMP%\MovPlayThumb.obj" "%TEMP%\MovPlayThumb.lib" "%TEMP%\MovPlayThumb.exp" 2>nul
cl /nologo /O1 /Gy /Gw /GL /EHsc /MT /utf-8 /I"%USERPROFILE%\movplay-build\ffmpeg-work\install\include" MovPlay.cpp /Fo%TEMP%\ /link /LTCG /OPT:REF /OPT:ICF /SUBSYSTEM:WINDOWS /OUT:..\MovPlay.exe
if errorlevel 1 exit /b 1
del /q "%TEMP%\MovPlay.obj" 2>nul

powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0package.ps1"
if errorlevel 1 exit /b 1
echo Done: %~dp0..\dist\MovPlaySetup.exe
