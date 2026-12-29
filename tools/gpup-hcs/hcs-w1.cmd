@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Option C step 5 (docs/GPUP_PLAN.md): the Windows 11 test VM's disk as an
rem HCS VM with Hyper-V's GPU-P. Run from an ELEVATED prompt in this folder,
rem with the test VM SHUT DOWN (after gpup-win-prep in the guest):
rem     hcs-w1.cmd PATH\disk.vdi [FOLDER-FOR-THE-VHD]
rem 1. converts the VDI to FOLDER\w11-gpup.vhd (default: the VDI's folder)
rem    unless that file exists already; the VDI is only read (and the open
rem    fails while vslop has it open)
rem 2. lists the GPU partition adapters (hcs-w1-gpus.txt)
rem 3. boots the VHD for up to 15 minutes with the host GPUs (Mirror; the
rem    RTX 3080 and the AMD iGPU): log hcs-w1-run.txt, screenshots, reports in
rem    hcs-w1-out\, lines appended to hcs-w1-com.txt go to the guest's SAC
rem    (COM1), a line "!stop" shuts the guest down and ends the run.
setlocal
cd /d "%~dp0"
if "%~1"=="" (echo usage: hcs-w1.cmd PATH\disk.vdi [FOLDER-FOR-THE-VHD] & goto :end)
set "VDI=%~f1"
set "VD=%~2"
if "%VD%"=="" set "VD=%~dp1"
if "%VD:~-1%"=="\" set "VD=%VD:~0,-1%"
set "VHD=%VD%\w11-gpup.vhd"
if exist "%~dp1snapshots.cfg" (echo %~dp1 has snapshots.cfg: the current disk state may be in a snapshot overlay, not in %~nx1. Ask Claude before converting. & goto :end)
if exist "%~dp1Snapshots\" (echo %~dp1 has a Snapshots folder: the current disk state may be in an overlay, not in %~nx1. Ask Claude before converting. & goto :end)
if exist "%VHD%" (
  echo using the existing %VHD% ^(delete it to convert again^)
) else (
  echo converting %VDI% to %VHD% ...
  gpup_hcs_probe.exe vdi2vhd "%VHD%" "%VDI%" > hcs-w1-convert.txt 2>&1
  if errorlevel 1 (type hcs-w1-convert.txt & echo conversion FAILED & goto :end)
  type hcs-w1-convert.txt
)
gpup_hcs_probe.exe service > hcs-w1-gpus.txt 2>&1
type nul > hcs-w1-com.txt
echo booting; log in hcs-w1-run.txt, screenshots in hcs-w1-out\ (up to 15 minutes) ...
gpup_hcs_probe.exe windows "%VHD%" --seconds 900 --out hcs-w1-out --com-in hcs-w1-com.txt > hcs-w1-run.txt 2>&1
echo done: hcs-w1-run.txt, hcs-w1-gpus.txt, hcs-w1-out\
:end
pause
