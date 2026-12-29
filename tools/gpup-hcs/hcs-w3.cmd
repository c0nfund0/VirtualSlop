@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Option C step 5, run 3 (docs/GPUP_PLAN.md): the converted Windows 11 disk
rem with Hyper-V's GPU-P in Mirror mode, new guest files from hcs-w3-in\.
rem Run from an ELEVATED prompt in this folder, the VM not running:
rem     hcs-w3.cmd PATH\w11-gpup.vhd
rem 1. once (no hcs-w3-put.ok yet): puts hcs-w3-in\* into the guest's
rem    C:\vslop-gpup by mounting the VHD (the new gpup-logon.ps1 fetches
rem    later updates itself over the HvSocket)
rem 2. boots it for up to 15 minutes: log hcs-w3-run.txt, screenshots and
rem    reports in hcs-w3-out\, hcs-w3-in\ served to the guest at each boot,
rem    lines appended to hcs-w3-com.txt go to SAC, "!stop" shuts it down.
setlocal
cd /d "%~dp0"
if "%~1"=="" (echo usage: hcs-w3.cmd PATH\w11-gpup.vhd & goto :end)
set "VHD=%~f1"
if /i "%~x1"==".vdi" set "VHD=%~dp1w11-gpup.vhd"
if /i not "%VHD:~-4%"==".vhd" (echo give disk.vdi or the converted w11-gpup.vhd & goto :end)
if not exist "%VHD%" (echo no %VHD%: run hcs-w1.cmd first, it makes the copy & goto :end)
echo booting the copy %VHD% (disk.vdi itself is never used)
if not exist hcs-w3-put.ok (
  powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0hcs-vhd-put.ps1" -Vhd "%VHD%" -From "%~dp0hcs-w3-in" > hcs-w3-put.txt 2>&1
  type hcs-w3-put.txt
  findstr /c:"put gpup-logon.ps1" hcs-w3-put.txt >nul && type nul > hcs-w3-put.ok
)
type nul > hcs-w3-com.txt
echo booting; log in hcs-w3-run.txt, screenshots in hcs-w3-out\ (up to 15 minutes) ...
gpup_hcs_probe.exe windows "%VHD%" --gpu mirror --seconds 900 --out hcs-w3-out --in hcs-w3-in --com-in hcs-w3-com.txt > hcs-w3-run.txt 2>&1
echo done: hcs-w3-run.txt, hcs-w3-out\
:end
pause
