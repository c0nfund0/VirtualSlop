@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem vslop GPU-P: start a dxgkrnl ETW trace on the host.
rem Run from an administrator command prompt:
rem   trace-start.cmd vslop    (before a vslop GPU-P round)
rem   trace-start.cmd wsl2     (before wsl-gpu-test.sh in WSL2)
rem The trace file goes next to this script: <name>-submit.etl.
setlocal
set NAME=%~1
if "%NAME%"=="" set NAME=vslop
set OUT=%~dp0
logman stop vslopdxg -ets >nul 2>&1
logman start vslopdxg -p Microsoft-Windows-DxgKrnl 0xFFFFFFFFFFFFFFFF 0xFF -o "%OUT%%NAME%-submit.etl" -ets -bs 1024 -nb 64 256 -mode Circular -max 1024
if errorlevel 1 (
  echo logman failed. Is this an administrator command prompt?
  exit /b 1
)
echo The trace is running into %NAME%-submit.etl (at most 1 GB, circular).
echo Now run the round, then: trace-stop.cmd %NAME%
