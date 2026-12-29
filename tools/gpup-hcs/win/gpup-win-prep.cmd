@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Option C step 5 (docs/GPUP_PLAN.md): prepares the Windows 11 test VM,
rem while it still runs under vslop, for booting as an HCS VM with GPU-P.
rem Run it from the share as the (administrator) user, NOT elevated:
rem     Win+R:  Z:\gpup-win\gpup-win-prep.cmd
rem It copies this folder to C:\vslop-gpup (an elevated session does not
rem see the share's drive letter), then runs C:\vslop-gpup\gpup-win-prep.ps1
rem elevated (UAC set to elevate without asking in the test VM), waits for
rem it, and copies prep-report.txt back next to this file.
rem Undo: the same with "remove" as argument (deletes the logon task).
setlocal
set "SRC=%~dp0"
set "DST=C:\vslop-gpup"
if not exist "%DST%" mkdir "%DST%"
if /i "%~1"=="remove" goto :run
robocopy "%SRC%." "%DST%" /E /R:1 /W:1 /NFL /NDL /NJH /NJS /NP /XF prep-report.txt
if errorlevel 8 (echo gpup-win-prep: copying to %DST% failed & pause & exit /b 1)
:run
set "ARGS=-NoProfile -ExecutionPolicy Bypass -File C:\vslop-gpup\gpup-win-prep.ps1"
if /i "%~1"=="remove" set "ARGS=%ARGS% -Remove"
powershell -NoProfile -Command "Start-Process powershell -Verb RunAs -Wait -WindowStyle Minimized -ArgumentList '%ARGS%'"
copy /y "%DST%\prep-report.txt" "%SRC%prep-report.txt" >nul
type "%DST%\prep-report.txt"
echo.
echo gpup-win-prep: done; the report is %SRC%prep-report.txt
timeout /t 15
