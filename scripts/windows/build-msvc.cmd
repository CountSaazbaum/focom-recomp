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
cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=cl -DCMAKE_BUILD_TYPE=Release "-DCMAKE_C_FLAGS_RELEASE=/O2 /bigobj /fp:precise /DNDEBUG" "-DCMAKE_EXE_LINKER_FLAGS_RELEASE=/INCREMENTAL:NO /MAP" -DFOCOM_TRACE=ON
if errorlevel 1 exit /b 1
rem Avoid running dozens of MSVC code generators on the large guest chunks.
set "CL=%CL% /cgthreads1"
cmake --build build --parallel 3
exit /b %errorlevel%
