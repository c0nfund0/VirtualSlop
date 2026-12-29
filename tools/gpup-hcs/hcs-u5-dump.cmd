@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Option C, Linux guest (docs/GPUP_PLAN.md 6.9): shows what is in a guest
rem state file: headers, file table, the UEFI variables (MokList's
rem certificates by subject). Only reads; the file may be in use.
rem     hcs-u5-dump.cmd [FILE.vmgs]
rem (default G:\VSlopVM\ubuntutest\ubuntu-gpup.vmgs), output in vmgs-dump.txt
setlocal
cd /d "%~dp0"
set "F=%~1"
if "%F%"=="" set "F=G:\VSlopVM\ubuntutest\ubuntu-gpup.vmgs"
if not exist vmgs-mok.exe (echo vmgs-mok.exe is missing in this folder & goto :end)
vmgs-mok.exe dump "%F%" > vmgs-dump.txt 2>&1
type vmgs-dump.txt
echo.
echo saved in vmgs-dump.txt
:end
pause
