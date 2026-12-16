@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem Build build\vslop.exe from src\. Run from an "x64 Native Tools Command Prompt for VS" (MSVC),
rem or with MinGW-w64 gcc on the PATH.
cd /d "%~dp0"
if not exist build mkdir build
if exist build\vslop.exe del build\vslop.exe
where cl >nul 2>nul
if %errorlevel%==0 (
    cl /nologo /O2 /W3 src\vslop.c /Fe:build\vslop.exe /Fo:build\
) else (
    gcc -O2 -Wall -o build\vslop.exe src\vslop.c -lwinhvplatform -lwinhvemulation -luser32 -lgdi32 -lwinmm -lws2_32 -liphlpapi -lbcrypt
)
if not exist build\vslop.exe (
    echo Build failed
    exit /b 1
)
copy /y tests\bootdemo.img build\ >nul
echo Built build\vslop.exe
