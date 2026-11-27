@echo off
setlocal
echo [1] cerco il WDK
set KITS=C:\Program Files (x86)\Windows Kits\10
set VER=
for /f "delims=" %%v in ('dir /b /ad /o-n "%KITS%\Include\10.*" 2^>nul') do if not defined VER set VER=%%v
if not defined VER goto :nowdk
echo     versione %VER%
if not exist "%KITS%\Include\%VER%\km\ntddk.h" goto :nohdr

echo [2] carico l'ambiente di compilazione
call "C:\Users\Francesco\Desktop\nova\tools\VSBuildTools\VC\Auxiliary\Build\vcvars64.bat"
if errorlevel 1 goto :novc

echo [3] preparo i percorsi
set WINC=%KITS%\Include\%VER%
set WLIB=%KITS%\Lib\%VER%\km\x64
if not exist "%WLIB%\ntoskrnl.lib" goto :nolib

echo [4] compilo
cl /nologo /c /kernel /GS- /D_AMD64_ /DAMD64_ /D_WIN32_WINNT=0x0A00 /DNTDDI_VERSION=0x0A000000 /I"%WINC%\km" /I"%WINC%\shared" /I"%WINC%\km\crt" /Fo:drv\smx_drv.obj drv\smx_drv.c
if errorlevel 1 goto :nocl

echo [5] linko
link /nologo /DRIVER /SUBSYSTEM:NATIVE /ENTRY:DriverEntry /OUT:rr_driver.sys drv\smx_drv.obj /LIBPATH:"%WLIB%" ntoskrnl.lib
if errorlevel 1 goto :nolink

echo [6] fatto: rr_driver.sys
pause
goto :eof

:nowdk
echo WDK non installato
pause
exit /b 1
:nohdr
echo Header km assenti
pause
exit /b 1
:novc
echo vcvars64 non trovato
pause
exit /b 1
:nolib
echo ntoskrnl.lib assente
pause
exit /b 1
:nocl
echo compilazione fallita
pause
exit /b 1
:nolink
echo link fallito
pause
exit /b 1