@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem Build build\vslop.exe and build\vslop-manager.exe from src\. Run from an "x64 Native Tools
rem Command Prompt for VS" (MSVC), or with MinGW-w64 gcc and windres on the PATH.
cd /d "%~dp0"
setlocal enabledelayedexpansion
if not exist build mkdir build
if exist build\vslop.exe del build\vslop.exe
if exist build\vslop-manager.exe del build\vslop-manager.exe
rem Every module of the machine (src\core, bios, dev, net, disk, ctl: one .c
rem each, docs\CODING.md), the Windows platform layer and its host contract.
set SRCS=src\vslop.c src\host\host_win.c src\host\sandbox_win.c src\host\host_fs_win.c src\host\host_audio.c
rem the screen recorder: AVI writer and JPEG encoder (both builds), Media Foundation's MP4
set SRCS=!SRCS! src\host\host_record.c src\host\rec_avi.c src\host\jpeg_enc.c src\host\rec_mf_win.c
for %%d in (core bios dev net disk ctl) do for %%f in (src\%%d\*.c) do set SRCS=!SRCS! %%f
rem The version: src\version.h, plus the git commit when git is there.
set VERDEF=
for /f %%g in ('git describe --always --dirty --abbrev^=10 2^>nul') do set VERDEF=-DVSLOP_GIT=\"%%g\"
rem Hardening (docs\CODING.md 6; tools\check_hardening.py --msvc checks it):
rem MSVC: /sdl (extra /GS checks, some warnings become errors), /GS stack
rem cookies, /guard:cf Control Flow Guard; link: ASLR incl. 64-bit, DEP,
rem CFG and CET shadow-stack compatibility. MinGW: as the Makefile.
set MSVC_HARDEN=/sdl /GS /guard:cf
set MSVC_LHARDEN=/guard:cf /DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA /CETCOMPAT
set GCC_HARDEN=-fstack-protector-strong -D_FORTIFY_SOURCE=2
set GCC_LHARDEN=-Wl,--dynamicbase -Wl,--nxcompat -Wl,--high-entropy-va -Wl,--image-base,0x140000000
rem libssp only if this MinGW has one (mingw-w64 11+ has the functions in its runtime)
where gcc >nul 2>nul && for /f "delims=" %%f in ('gcc -print-file-name^=libssp.a') do if exist "%%f" set GCC_LHARDEN=!GCC_LHARDEN! -Wl,-Bstatic -lssp -Wl,-Bdynamic
where cl >nul 2>nul
if %errorlevel%==0 (
    if not exist build\obj mkdir build\obj
    rc /nologo /i src /fo build\vslop.res src\vslop.rc
    cl /nologo /O2 /W3 %MSVC_HARDEN% /D_CRT_SECURE_NO_WARNINGS %VERDEF% /Isrc !SRCS! build\vslop.res /Fe:build\vslop.exe /Fo:build\obj\ /link /MANIFEST:NO %MSVC_LHARDEN%
    rc /nologo /i src /fo build\manager.res src\manager.rc
    cl /nologo /O2 /W3 %MSVC_HARDEN% /D_CRT_SECURE_NO_WARNINGS %VERDEF% /Isrc src\manager_win.c src\core\vslop_config.c build\manager.res /Fe:build\vslop-manager.exe /Fo:build\obj\ /link /MANIFEST:NO /SUBSYSTEM:WINDOWS %MSVC_LHARDEN%
) else (
    windres -Isrc src\vslop.rc -O coff -o build\vslop_res.o
    gcc -O2 -Wall %GCC_HARDEN% %VERDEF% -Isrc -o build\vslop.exe !SRCS! build\vslop_res.o %GCC_LHARDEN% -lwinhvplatform -lwinhvemulation -luser32 -lgdi32 -lshell32 -lole32 -lwinmm -lws2_32 -liphlpapi -lbcrypt -lmfuuid
    windres -Isrc src\manager.rc -O coff -o build\manager_res.o
    gcc -O2 -Wall %GCC_HARDEN% %VERDEF% -Isrc -municode -mwindows -o build\vslop-manager.exe src\manager_win.c src\core\vslop_config.c build\manager_res.o %GCC_LHARDEN% -lcomctl32 -lcomdlg32 -lshell32 -lole32 -lws2_32 -lbcrypt -lgdi32 -luser32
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
