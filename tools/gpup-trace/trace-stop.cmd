@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem vslop GPU-P: stop the dxgkrnl ETW trace and turn it into CSV.
rem Run from the same administrator command prompt: trace-stop.cmd vslop
rem (or wsl2: the name given to trace-start.cmd).
setlocal
set NAME=%~1
if "%NAME%"=="" set NAME=vslop
set OUT=%~dp0
logman stop vslopdxg -ets
if errorlevel 1 echo logman stop failed (was the trace started?)
tracerpt "%OUT%%NAME%-submit.etl" -o "%OUT%%NAME%-submit.csv" -of CSV -y
rem the provider's event layouts (field names), once: the CSV has values only
if not exist "%OUT%dxgkrnl-events.txt" wevtutil gp Microsoft-Windows-DxgKrnl /ge /gm:true > "%OUT%dxgkrnl-events.txt"
echo.
echo Done: %NAME%-submit.etl, %NAME%-submit.csv, dxgkrnl-events.txt
if /i "%NAME%"=="vslop" (
  echo.
  echo For the size check's two numbers ^(only in the watchdog's in-memory log^),
  echo while vslop still runs: Task Manager, Details, right-click "System",
  echo "Create live kernel memory dump file", "Full live kernel dump", then
  echo   powershell -ExecutionPolicy Bypass -File "%OUT%wdlog-find.ps1"
)
