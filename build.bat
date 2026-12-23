@echo off
setlocal
cd /d "%~dp0"

set "gc_suffix="
set "gc_crt=/MD /DNDEBUG"
if /i "%~1"=="Debug" (
    set "gc_suffix=_d"
    set "gc_crt=/MDd /D_DEBUG"
)
if not "%~1"=="" if /i not "%~1"=="Release" if /i not "%~1"=="Debug" (
    echo Usage: build.bat [Release^|Debug] >&2
    exit /b 2
)

for %%i in ("%~dp0..\plugable-gc") do set "gc_host=%%~fi"
for /f "tokens=3" %%i in ('findstr /b /c:"#define PY_MAJOR_VERSION " "%gc_host%\Include\patchlevel.h"') do set "gc_major=%%i"
for /f "tokens=3" %%i in ('findstr /b /c:"#define PY_MINOR_VERSION " "%gc_host%\Include\patchlevel.h"') do set "gc_minor=%%i"
if not defined gc_major exit /b 1
if not defined gc_minor exit /b 1
set "gc_import=%gc_host%\PCbuild\amd64\python%gc_major%%gc_minor%%gc_suffix%.lib"
if not exist "%gc_import%" (
    echo Build the matching x64 GIL configuration in plugable-gc first. >&2
    exit /b 1
)

call "%gc_host%\PCbuild\env.bat" amd64
where cl.exe >nul 2>nul || exit /b 1
if not exist build mkdir build
cl /nologo /LD /std:c11 /experimental:c11atomics /O2 /W3 /DPy_BUILD_CORE_MODULE %gc_crt% ^
    /I"%gc_host%\PC" /I"%gc_host%\Include" /I"%gc_host%\Include\internal" ^
    /Fo"build\gc%gc_suffix%.obj" ^
    /Fe"build\cinderx_gc%gc_suffix%.dll" parallel_gc.c /link "%gc_import%"
exit /b %errorlevel%
