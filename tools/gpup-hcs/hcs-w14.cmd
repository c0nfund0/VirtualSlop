@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Option C step 5b, run 14 (docs/GPUP_PLAN.md 5.20): the converted Windows 11 disk with
rem GPU-P (Mirror) and a live window on its screen (gpup_hcs_view.exe:
rem keyboard and mouse go to the VM; no guest software, works on Home).
rem Run from an ELEVATED prompt in this folder, the VM not running:
rem     hcs-w14.cmd PATH\disk.vhd     (the converted copy; or PATH\disk.vdi: then
rem                                    disk.vhd, else w11-gpup.vhd, next to it)
rem It boots the converted copy for up to 30 minutes: log hcs-w14-run.txt;
rem screenshots, reports and view-measure.txt (what the window showed, per
rem second) in hcs-w14-out\; hcs-w14-in\ is served to the guest at each boot
rem (gpup-logon.ps1 updates itself from it); lines appended to
rem hcs-w14-com.txt go to SAC, "!stop" shuts the VM down. Closing the live
rem window does not stop the VM; gpup_hcs_view.exe can be started again by
rem hand with the pipe name from hcs-w14-run.txt. If the window ends, the
rem log says so with its exit code and it is started once more
rem (view-measure-2.txt).
rem Viewer variants without a rebuild: set VSLOP_VIEW_FLAGS before running,
rem e.g.  set VSLOP_VIEW_FLAGS=--events on --diag
rem Default here: --events on. Earlier runs opened two windows: the RDP one (works from
rem the boot screen on, also UAC/logon) and the fast view (raw frames from
rem vslop-screen.exe in the guest, after logon; fastview-measure.txt). The basic session needs the VM
rem worker's TLS certificate (hcs-cert.cmd); the log starts with a check.
rem Run 14: as run 13 (one window, the VSlopScreen service), and: the
rem 165 Hz virtual monitor is on only while the fast stream runs and RDP
rem is not chosen by hand, so RDP always shows the live desktop: choosing
rem RDP (Ctrl+Alt+F or the window menu) turns it off, the fast view turns
rem it on again; no stream for 10 s turns it off too. Boot and the logon
rem screen start on Hyper-V Video (RDP) until the stream is up. The
rem capture restarts on each desktop change (logon, lock, UAC, logoff).
rem Results: hcs-w14-out\fastview-measure.txt, view-measure*.txt, text
rem items vslop-service.log, vslop-screen.log (sent on every change),
rem vdd.txt, service-install.txt.
rem Fast view options: VSLOP_FAST_FLAGS, default "--automark 500".
setlocal
if not defined VSLOP_VIEW_FLAGS set "VSLOP_VIEW_FLAGS=--events on"
if not defined VSLOP_FAST_FLAGS set "VSLOP_FAST_FLAGS=--automark 500"
cd /d "%~dp0"
if "%~1"=="" (echo usage: hcs-w14.cmd PATH\disk.vdi & goto :end)
set "VHD=%~f1"
if /i "%~x1"==".vdi" set "VHD=%~dp1w11-gpup.vhd"
if /i "%~x1"==".vdi" if exist "%~dp1disk.vhd" set "VHD=%~dp1disk.vhd"
if /i not "%VHD:~-4%"==".vhd" (echo give the converted .vhd or disk.vdi & goto :end)
if not exist "%VHD%" (echo no %VHD%: run hcs-w1.cmd first, it makes the copy & goto :end)
if defined VSLOP_VIEW_FLAGS echo live window options: %VSLOP_VIEW_FLAGS%
if defined VSLOP_FAST_FLAGS echo fast view options: %VSLOP_FAST_FLAGS%
if not exist gpup_hcs_view.exe (echo gpup_hcs_view.exe is missing in this folder & goto :end)
echo booting the copy %VHD% (disk.vdi itself is never used)
type nul > hcs-w14-com.txt
gpup_hcs_probe.exe vmms-cert check
echo booting with the live window; log in hcs-w14-run.txt, output in hcs-w14-out\ (up to 30 minutes) ...
gpup_hcs_probe.exe windows "%VHD%" --gpu mirror --seconds 1800 --cpus 8 --memory 8192 --view --one-window --out hcs-w14-out --in hcs-w14-in --com-in hcs-w14-com.txt > hcs-w14-run.txt 2>&1
echo done: hcs-w14-run.txt, hcs-w14-out\ (view-measure.txt: the RDP window, fastview-measure.txt: the fast view)
:end
pause
