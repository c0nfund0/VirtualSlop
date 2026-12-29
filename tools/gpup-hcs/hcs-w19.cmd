@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Option C step 5b, run 19 (docs/GPUP_PLAN.md 5.25): the converted Windows 11 disk with
rem GPU-P (Mirror) and a live window on its screen (gpup_hcs_view.exe:
rem keyboard and mouse go to the VM; no guest software, works on Home).
rem Run from an ELEVATED prompt in this folder, the VM not running:
rem     hcs-w19.cmd PATH\disk.vhd     (the converted copy; or PATH\disk.vdi: then
rem                                    disk.vhd, else w11-gpup.vhd, next to it)
rem It boots the converted copy for up to 30 minutes: log hcs-w19-run.txt;
rem screenshots, reports and view-measure.txt (what the window showed, per
rem second) in hcs-w19-out\; hcs-w19-in\ is served to the guest at each boot
rem (gpup-logon.ps1 updates itself from it); lines appended to
rem hcs-w19-com.txt go to SAC, "!stop" shuts the VM down. Closing the live
rem window does not stop the VM; gpup_hcs_view.exe can be started again by
rem hand with the pipe name from hcs-w19-run.txt. If the window ends, the
rem log says so with its exit code and it is started once more
rem (view-measure-2.txt).
rem Viewer variants without a rebuild: set VSLOP_VIEW_FLAGS before running,
rem e.g.  set VSLOP_VIEW_FLAGS=--events on --diag
rem Default here: --events on. Earlier runs opened two windows: the RDP one (works from
rem the boot screen on, also UAC/logon) and the fast view (raw frames from
rem vslop-screen.exe in the guest, after logon; fastview-measure.txt). The basic session needs the VM
rem worker's TLS certificate (hcs-cert.cmd); the log starts with a check.
rem Run 19: as run 18 with Secure Boot on (the Microsoft Windows template)
rem and a kept guest state file next to the disk (disk.vmgs: UEFI variables,
rem made on the first run). No vTPM yet: a BitLocker drive protected by the
rem old vslop TPM asks for its recovery key. The guest reports
rem Confirm-SecureBootUEFI, BitLocker, TPM and the display drivers
rem (secureboot.txt). The machine pipe also takes keys/type/shot.
rem Fast view options: VSLOP_FAST_FLAGS, default "--automark 500".
setlocal
if not defined VSLOP_VIEW_FLAGS set "VSLOP_VIEW_FLAGS=--events on"
if not defined VSLOP_FAST_FLAGS set "VSLOP_FAST_FLAGS=--automark 500"
cd /d "%~dp0"
if "%~1"=="" (echo usage: hcs-w19.cmd PATH\disk.vdi & goto :end)
set "VHD=%~f1"
if /i "%~x1"==".vdi" set "VHD=%~dp1w11-gpup.vhd"
if /i "%~x1"==".vdi" if exist "%~dp1disk.vhd" set "VHD=%~dp1disk.vhd"
if /i not "%VHD:~-4%"==".vhd" (echo give the converted .vhd or disk.vdi & goto :end)
if not exist "%VHD%" (echo no %VHD%: run hcs-w1.cmd first, it makes the copy & goto :end)
if defined VSLOP_VIEW_FLAGS echo live window options: %VSLOP_VIEW_FLAGS%
if defined VSLOP_FAST_FLAGS echo fast view options: %VSLOP_FAST_FLAGS%
if not exist gpup_hcs_view.exe (echo gpup_hcs_view.exe is missing in this folder & goto :end)
for %%I in ("%VHD%") do set "VMGS=%%~dpnI.vmgs"
echo guest state (UEFI variables): %VMGS%
echo booting the copy %VHD% (disk.vdi itself is never used)
echo putting the guest service files (hcs-w19-put) into the disk ...
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0hcs-vhd-put.ps1" -Vhd "%VHD%" -From "%~dp0hcs-w19-put" > hcs-w19-put.txt 2>&1
if errorlevel 1 (type hcs-w19-put.txt & echo could not put the files into the disk; is the VM still running? & goto :end)
type hcs-w19-put.txt
type nul > hcs-w19-com.txt
gpup_hcs_probe.exe vmms-cert check
echo booting with the live window; log in hcs-w19-run.txt, output in hcs-w19-out\ (up to 30 minutes) ...
gpup_hcs_probe.exe windows "%VHD%" --gpu mirror --seconds 1800 --cpus 8 --memory 8192 --view --one-window --out hcs-w19-out --in hcs-w19-in --com-in hcs-w19-com.txt --secure-boot --guest-state "%VMGS%" > hcs-w19-run.txt 2>&1
echo done: hcs-w19-run.txt, hcs-w19-out\ (view-measure.txt: the RDP window, fastview-measure.txt: the fast view)
:end
pause
