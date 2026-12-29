@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Option C, Linux guest step 1 (docs/GPUP_PLAN.md 6.1): an installed Ubuntu
rem disk as an HCS VM with GPU-P (Mirror) and the live RDP window.
rem Run from an ELEVATED prompt in this folder, the vslop VM SHUT DOWN and
rem any snapshot merge finished:
rem     hcs-u1.cmd PATH\disk.vdi [FOLDER-FOR-THE-VHD]
rem 1. converts the VDI to FOLDER\ubuntu-gpup.vhd (default: the VDI's folder)
rem    unless that file exists already; the VDI is only read (the open fails
rem    while vslop has it open). Refuses while the VM has snapshots.
rem 2. boots the copy for up to 30 minutes: UEFI, Secure Boot off, the VHD on
rem    synthetic SCSI, synthetic video in the live window (gpup_hcs_view.exe),
rem    8 CPUs, 8 GB, COM1, HvSocket, the host GPUs added after start. No
rem    network. Log hcs-u1-run.txt, output in hcs-u1-out\; a line "!stop"
rem    appended to hcs-u1-com.txt shuts the guest down. Closing the window
rem    does not stop the VM: shut Ubuntu down from its menu, or "!stop".
rem The window needs the VM worker's TLS certificate (hcs-cert.cmd, already
rem made on this host); the log starts with a check.
setlocal
cd /d "%~dp0"
if "%~1"=="" (echo usage: hcs-u1.cmd PATH\disk.vdi [FOLDER-FOR-THE-VHD] & goto :end)
set "VDI=%~f1"
if /i not "%~x1"==".vdi" (echo give the VM's disk.vdi & goto :end)
if not exist "%VDI%" (echo no %VDI% & goto :end)
set "VD=%~2"
if "%VD%"=="" set "VD=%~dp1"
if "%VD:~-1%"=="\" set "VD=%VD:~0,-1%"
set "VHD=%VD%\ubuntu-gpup.vhd"
if not exist gpup_hcs_view.exe (echo gpup_hcs_view.exe is missing in this folder & goto :end)
if exist "%VHD%" goto :have
if exist "%~dp1snapshots.cfg" (echo %~dp1 has snapshots.cfg: the current disk state may be in a snapshot overlay, not in %~nx1. Finish or check the merge, ask Claude. & goto :end)
if exist "%~dp1Snapshots\" (dir /b /a-d "%~dp1Snapshots" 2>nul | findstr . >nul && (echo %~dp1Snapshots has files: the current disk state may be in an overlay, not in %~nx1. Finish or check the merge, ask Claude. & goto :end))
echo converting %VDI% to %VHD% (the VDI is only read) ...
gpup_hcs_probe.exe vdi2vhd "%VHD%" "%VDI%" > hcs-u1-convert.txt 2>&1
if errorlevel 1 (type hcs-u1-convert.txt & echo conversion FAILED & goto :end)
type hcs-u1-convert.txt
goto :boot
:have
echo using the existing %VHD% (delete it to convert again)
:boot
type nul > hcs-u1-com.txt
gpup_hcs_probe.exe vmms-cert check
echo booting the copy %VHD% with the live window; log in hcs-u1-run.txt (up to 30 minutes) ...
gpup_hcs_probe.exe linux-vhd "%VHD%" --gpu mirror --seconds 1800 --cpus 8 --memory 8192 --view --out hcs-u1-out --com-in hcs-u1-com.txt > hcs-u1-run.txt 2>&1
echo done: hcs-u1-run.txt, hcs-u1-out\ (view-measure.txt: what the window showed)
:end
pause
