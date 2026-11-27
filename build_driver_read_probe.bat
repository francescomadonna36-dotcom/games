@echo off
call "C:\Users\Francesco\Desktop\nova\tools\VSBuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 exit /b 1
cl /nologo /O2 /D_CRT_SECURE_NO_WARNINGS driver_read_probe.c rr_mem.c /link /out:driver_read_probe.exe advapi32.lib
exit /b %errorlevel%
