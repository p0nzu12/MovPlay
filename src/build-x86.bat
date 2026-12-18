@echo off
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR exit /b 1
call "%VSDIR%\VC\Auxiliary\Build\vcvars32.bat" >nul
if errorlevel 1 exit /b 1
cd /d "%~dp0"
set "OUT=%USERPROFILE%\movplay-build\build32-1"
if not exist "%OUT%" mkdir "%OUT%"
cl /nologo /O2 /Gy /Gw /EHsc /MT /utf-8 /I"%USERPROFILE%\movplay-build\build32-1\ffmpeg-work\install\include" /LD MovPlayThumb.cpp /Fo"%OUT%\MovPlayThumb.obj" /link /OPT:REF /OPT:ICF /DEF:MovPlayThumb.def /OUT:"%OUT%\MovPlayThumb.dll" /IMPLIB:"%OUT%\MovPlayThumb.lib"
if errorlevel 1 exit /b 1
cl /nologo /O1 /Gy /Gw /GL /EHsc /MT /utf-8 /I"%USERPROFILE%\movplay-build\build32-1\ffmpeg-work\install\include" MovPlay.cpp /Fo"%OUT%\MovPlay.obj" /link /LTCG /OPT:REF /OPT:ICF /SUBSYSTEM:WINDOWS /OUT:"%OUT%\MovPlay.exe"
if errorlevel 1 exit /b 1
if exist ..\tests\thumbcmp\thumbcmp.cpp cl /nologo /O2 /EHsc /utf-8 ..\tests\thumbcmp\thumbcmp.cpp /Fo"%OUT%\thumbcmp.obj" /Fe"%OUT%\thumbcmp.exe"
if errorlevel 1 exit /b 1
if /i "%1"=="compile" exit /b 0
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0package.ps1" -X86Root "%OUT%"
exit /b %errorlevel%
