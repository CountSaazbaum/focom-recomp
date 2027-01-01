@echo off
setlocal
set "vswhere=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%vswhere%" (
    echo Visual Studio Installer and x64 C++ Build Tools are required. 1>&2
    exit /b 1
)
for /f "usebackq delims=" %%i in (`"%vswhere%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "vs=%%i"
if not defined vs (
    echo No Visual Studio installation with x64 C++ tools found. 1>&2
    exit /b 1
)
call "%vs%\VC\Auxiliary\Build\vcvars64.bat"
if errorlevel 1 exit /b 1
if "%1"=="portable-entry" goto portable_entry
if "%1"=="launcher-test" goto launcher_test
cl /nologo /std:c++17 /O2 /EHsc /W4 /WX /MT "%~dp0playtest-debug.cpp" dbghelp.lib advapi32.lib user32.lib /link /Brepro
if errorlevel 1 exit /b 1
if "%1"=="test" cl /nologo /W4 /WX /MT "%~dp0..\..\tests\playtest-debug-fixture.c" /Fe:focom.exe
exit /b %errorlevel%

:portable_entry
rc /nologo entry.rc
if errorlevel 1 exit /b 1
cl /nologo /utf-8 /std:c++17 /await:strict /O2 /EHsc /W4 /WX /MT "%~dp0..\portable\entry.cpp" entry.res user32.lib /Fe:FoCom-Recomp.exe /link /SUBSYSTEM:WINDOWS /Brepro
exit /b %errorlevel%

:launcher_test
cl /nologo /utf-8 /std:c++17 /await:strict /EHsc /W4 /WX /MT "%~dp0..\..\tests\native_launcher.cpp" /Fe:launcher-test.exe
exit /b %errorlevel%
