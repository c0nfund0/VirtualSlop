@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem test1-relay-control (docs/GPUP_PLAN.md): the D3D11 control workload once
rem unmodified, then once per relay step, each inside a DxgKrnl ETW trace
rem when elevated (trace-start.cmd / trace-stop.cmd from tools/gpup-trace,
rem next to this script). Logs and traces go next to this script.
rem Extra arguments go to every run, e.g. --adapter=HI:LO or --name=RTX.
rem VSLOP_NOPAUSE=1: no pause at the end.
setlocal EnableExtensions
echo Save your work first: a bad submission can reset the display driver.
echo.
set "HERE=%~dp0"
set "EXE=%HERE%gpup-relay-control.exe"
set "LOGS=%HERE%relay-logs"
set "EXTRA=%*"
if not exist "%EXE%" goto noexe
if not exist "%LOGS%" mkdir "%LOGS%"
set ETW=1
net session >nul 2>&1
if errorlevel 1 set ETW=0
if not exist "%HERE%trace-start.cmd" set ETW=0
if "%ETW%"=="0" echo No ETW trace: this prompt is not elevated, or trace-start.cmd is missing. The runs go ahead without it.
if "%ETW%"=="1" echo Elevated: each run is recorded with the DxgKrnl ETW trace, as in test83.
set "SUMMARY=%LOGS%\summary.txt"
> "%SUMMARY%" echo test1-relay-control summary
>> "%SUMMARY%" echo extra arguments: %EXTRA%
set STOP=0

call :step direct "--direct"
if not "%RC%"=="0" echo The direct baseline did not pass: the relay steps are not run.
if not "%RC%"=="0" >> "%SUMMARY%" echo STOPPED: the direct baseline did not pass
if not "%RC%"=="0" goto done
for %%G in (none adapter device alloc sync submit) do call :relaystep %%G
goto done

:relaystep
if "%STOP%"=="1" exit /b 0
call :step relay-%1 "--relay=%1"
if "%RC%"=="3" set STOP=1
if "%STOP%"=="1" echo The device was removed in relay-%1: the later steps are not run.
if "%STOP%"=="1" >> "%SUMMARY%" echo STOPPED after relay-%1: the device was removed
exit /b 0

:step
echo.
echo === %1
if "%ETW%"=="1" call "%HERE%trace-start.cmd" %1 >> "%LOGS%\etw.txt" 2>&1
"%EXE%" %~2 --log="%LOGS%\%1.log" %EXTRA% > "%LOGS%\%1.out" 2>&1
set RC=%errorlevel%
if "%ETW%"=="1" call "%HERE%trace-stop.cmd" %1 >> "%LOGS%\etw.txt" 2>&1
findstr /b /c:"RESULT" /c:"RELAY" /c:"SUBMIT" /c:"FIRST" /c:"NOTE" /c:"COVERAGE" /c:"HOOKS" "%LOGS%\%1.out"
echo.>> "%SUMMARY%"
>> "%SUMMARY%" echo === %1 exit %RC%
findstr /b /c:"RESULT" /c:"RELAY" /c:"SUBMIT" /c:"FIRST" /c:"NOTE" /c:"COVERAGE" /c:"HOOKS" "%LOGS%\%1.out" >> "%SUMMARY%"
exit /b 0

:noexe
echo gpup-relay-control.exe is not next to this script.
set RC=2
goto end

:done
echo.
echo Done. Send back: relay-logs\summary.txt, the relay-logs\*.log and *.out files,
echo and, if traced, the *-submit.csv files next to this script plus dxgkrnl-events.txt.
echo Mask your user name in paths first.
set RC=0
:end
if not "%VSLOP_NOPAUSE%"=="1" pause
exit /b %RC%
