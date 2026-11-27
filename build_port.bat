@echo off
setlocal
cd /d "%~dp0"
cls
echo ==================================================
echo  Build RobRunPort.exe
echo ==================================================
echo.

set "PF=%ProgramFiles%"
set "PF86=%ProgramFiles(x86)%"

set "VSWHERE=%PF86%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VSDIR="

if exist "%VSWHERE%" for /f "usebackq delims=" %%I in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%I"

if not defined VSDIR if exist "%PF%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsall.bat" set "VSDIR=%PF%\Microsoft Visual Studio\2022\Community"
if not defined VSDIR if exist "%PF%\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvarsall.bat" set "VSDIR=%PF%\Microsoft Visual Studio\2022\Professional"
if not defined VSDIR if exist "%PF%\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvarsall.bat" set "VSDIR=%PF%\Microsoft Visual Studio\2022\Enterprise"
if not defined VSDIR if exist "%PF86%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat" set "VSDIR=%PF86%\Microsoft Visual Studio\2022\BuildTools"

if not defined VSDIR goto novs

echo VS: %VSDIR%
call "%VSDIR%\VC\Auxiliary\Build\vcvarsall.bat" x64
if errorlevel 1 goto fail

set WV2INC=/I"%~dp0WebView2SDK\include"
set WV2LIB=/LIBPATH:"%~dp0WebView2SDK\lib\x64"

if not exist "%~dp0WebView2SDK\lib\x64\WebView2LoaderStatic.lib" goto nolib

del /q *.obj 2>nul
del /q app.res 2>nul

set "CFLAGS=/nologo /c /MT /O2 /W3 /D_CRT_SECURE_NO_WARNINGS /DNDEBUG"
set "CXXFLAGS=%CFLAGS% /EHsc"

echo [1/9] rr_esp.c
cl %CFLAGS% rr_esp.c || goto fail

echo [2/9] rr_game.c
cl %CFLAGS% rr_game.c || goto fail

echo [3/9] rr_mem.c
cl %CFLAGS% rr_mem.c || goto fail

echo [4/9] rr_unity.c
cl %CFLAGS% rr_unity.c || goto fail

echo [5/9] rr_chain.c
cl %CFLAGS% rr_chain.c || goto fail

echo [6/9] rr_draw.c rr_aim.c rr_silent.c rr_weapon.c rr_recoil_input.cpp rr_los_geom.c rr_los_capture.c rr_los_runtime.c rr_los.c
cl %CFLAGS% rr_draw.c || goto fail
cl %CFLAGS% rr_aim.c || goto fail
cl %CFLAGS% rr_silent.c || goto fail
cl %CFLAGS% rr_weapon.c || goto fail
cl %CFLAGS% rr_driver.c || goto fail
cl %CXXFLAGS% rr_recoil_input.cpp || goto fail
cl %CFLAGS% rr_los_geom.c || goto fail
cl %CFLAGS% rr_los_capture.c || goto fail
cl %CFLAGS% rr_los_runtime.c || goto fail
cl %CFLAGS% rr_los.c || goto fail

echo [7/9] gpu.cpp + menu_webview.cpp
cl %CXXFLAGS% gpu.cpp || goto fail
cl %CXXFLAGS% %WV2INC% menu_webview.cpp || goto fail

echo [8/9] rr_spawn.c rr_nodescan.c rr_classscan.c + rr_find.c
cl %CFLAGS% rr_spawn.c || goto fail
cl %CFLAGS% rr_nodescan.c || goto fail
cl %CFLAGS% rr_classscan.c || goto fail
cl %CFLAGS% rr_find.c || goto fail

echo [9/9] resources + link
rc /nologo /fo app.res app.rc || goto fail
link /nologo /OUT:RobRunPort.exe /SUBSYSTEM:WINDOWS /MACHINE:X64 %WV2LIB% *.obj app.res || goto fail

echo.
echo BUILD_OK
echo.
pause
exit /b 0

:novs
echo.
echo Visual Studio con i tool C++ non trovato.
echo.
goto fail

:nolib
echo.
echo WebView2LoaderStatic.lib non trovata in WebView2SDK\lib\x64.
echo.
goto fail

:fail
echo.
echo --------------------------------------------------
echo BUILD_FAIL  - vedi la riga di errore qui sopra
echo --------------------------------------------------
pause
exit /b 1