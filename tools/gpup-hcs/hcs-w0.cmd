@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Option C step 5, on the host, NOT elevated (docs/GPUP_PLAN.md): puts the
rem guest files and the host's NVIDIA driver package into the test VM's
rem share (default: ..\win11-out\share next to this folder) as gpup-win\.
rem     hcs-w0.cmd [SHARE-FOLDER]
cd /d "%~dp0"
if "%~1"=="" (
  powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0hcs-w0.ps1" > hcs-w0.txt 2>&1
) else (
  powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0hcs-w0.ps1" -Share "%~1" > hcs-w0.txt 2>&1
)
type hcs-w0.txt
pause
