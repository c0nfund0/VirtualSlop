@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem Build build\vslop.exe and build\vslop-manager.exe from src\. Run from an "x64 Native Tools
rem Command Prompt for VS" (MSVC), or with MinGW-w64 gcc and windres on the PATH.
cd /d "%~dp0"
if not exist build mkdir build
if exist build\vslop.exe del build\vslop.exe
if exist build\vslop-manager.exe del build\vslop-manager.exe
where cl >nul 2>nul
if %errorlevel%==0 (
    rc /nologo /i src /fo build\vslop.res src\vslop.rc
    cl /nologo /O2 /W3 src\vslop.c build\vslop.res /Fe:build\vslop.exe /Fo:build\ /link /MANIFEST:NO
    rc /nologo /i src /fo build\manager.res src\manager.rc
    cl /nologo /O2 /W3 src\manager_win.c build\manager.res /Fe:build\vslop-manager.exe /Fo:build\ /link /MANIFEST:NO /SUBSYSTEM:WINDOWS
) else (
    windres -Isrc src\vslop.rc -O coff -o build\vslop_res.o
    gcc -O2 -Wall -o build\vslop.exe src\vslop.c build\vslop_res.o -lwinhvplatform -lwinhvemulation -luser32 -lgdi32 -lwinmm -lws2_32 -liphlpapi -lbcrypt
    windres -Isrc src\manager.rc -O coff -o build\manager_res.o
    gcc -O2 -Wall -municode -mwindows -o build\vslop-manager.exe src\manager_win.c build\manager_res.o -lcomctl32 -lcomdlg32 -lshell32 -lole32 -lws2_32 -lbcrypt -lgdi32 -luser32
)
if not exist build\vslop.exe (
    echo Build failed: vslop.exe
    exit /b 1
)
if not exist build\vslop-manager.exe (
    echo Build failed: vslop-manager.exe
    exit /b 1
)
copy /y tests\bootdemo.img build\ >nul
echo Built build\vslop.exe and build\vslop-manager.exe
