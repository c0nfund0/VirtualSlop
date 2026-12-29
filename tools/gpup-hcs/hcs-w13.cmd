@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Option C step 5b, run 13 (docs/GPUP_PLAN.md 5.19): the converted Windows 11 disk with
rem GPU-P (Mirror) and a live window on its screen (gpup_hcs_view.exe:
rem keyboard and mouse go to the VM; no guest software, works on Home).
rem Run from an ELEVATED prompt in this folder, the VM not running:
rem     hcs-w13.cmd PATH\disk.vdi     (or PATH\w11-gpup.vhd, the copy hcs-w1 made)
rem It boots the copy w11-gpup.vhd for up to 30 minutes: log hcs-w13-run.txt;
rem screenshots, reports and view-measure.txt (what the window showed, per
rem second) in hcs-w13-out\; hcs-w13-in\ is served to the guest at each boot
rem (gpup-logon.ps1 updates itself from it); lines appended to
rem hcs-w13-com.txt go to SAC, "!stop" shuts the VM down. Closing the live
rem window does not stop the VM; gpup_hcs_view.exe can be started again by
rem hand with the pipe name from hcs-w13-run.txt. If the window ends, the
rem log says so with its exit code and it is started once more
rem (view-measure-2.txt).
rem Viewer variants without a rebuild: set VSLOP_VIEW_FLAGS before running,
rem e.g.  set VSLOP_VIEW_FLAGS=--events on --diag
rem Default here: --events on. Earlier runs opened two windows: the RDP one (works from
rem the boot screen on, also UAC/logon) and the fast view (raw frames from
rem vslop-screen.exe in the guest, after logon; fastview-measure.txt). The basic session needs the VM
rem worker's TLS certificate (hcs-cert.cmd); the log starts with a check.
rem Run 13: ONE window. It shows RDP from boot and switches to the fast
rem view once the guest's VSlopScreen service streams (logon screen, lock
rem screen and UAC included); back to RDP when the stream stops.
rem Ctrl+Alt+F or the window menu (click the icon at the top left) switches
rem by hand; "Automatic" in that menu goes back to switching by itself.
rem Games that hide or clip the pointer get relative mouse moves: the window
rem captures the mouse, Ctrl+Alt releases it, a click takes it again.
rem The service owns the 165 Hz virtual monitor: on while it runs, off when
rem it stops (then the guest has only Hyper-V Video, which RDP shows).
rem Results: hcs-w13-out\fastview-measure.txt (switches, relative mouse,
rem per-frame timing), view-measure.txt, text items vdd.txt,
rem service-install.txt, vslop-service.log, vslop-screen.log.
rem Fast view options: VSLOP_FAST_FLAGS, default "--automark 500".
setlocal
if not defined VSLOP_VIEW_FLAGS set "VSLOP_VIEW_FLAGS=--events on"
if not defined VSLOP_FAST_FLAGS set "VSLOP_FAST_FLAGS=--automark 500"
cd /d "%~dp0"
if "%~1"=="" (echo usage: hcs-w13.cmd PATH\disk.vdi & goto :end)
set "VHD=%~f1"
if /i "%~x1"==".vdi" set "VHD=%~dp1w11-gpup.vhd"
if /i not "%VHD:~-4%"==".vhd" (echo give disk.vdi or the converted w11-gpup.vhd & goto :end)
if not exist "%VHD%" (echo no %VHD%: run hcs-w1.cmd first, it makes the copy & goto :end)
if defined VSLOP_VIEW_FLAGS echo live window options: %VSLOP_VIEW_FLAGS%
if defined VSLOP_FAST_FLAGS echo fast view options: %VSLOP_FAST_FLAGS%
if not exist gpup_hcs_view.exe (echo gpup_hcs_view.exe is missing in this folder & goto :end)
echo booting the copy %VHD% (disk.vdi itself is never used)
type nul > hcs-w13-com.txt
gpup_hcs_probe.exe vmms-cert check
echo booting with the live window; log in hcs-w13-run.txt, output in hcs-w13-out\ (up to 30 minutes) ...
gpup_hcs_probe.exe windows "%VHD%" --gpu mirror --seconds 1800 --cpus 8 --memory 8192 --view --one-window --out hcs-w13-out --in hcs-w13-in --com-in hcs-w13-com.txt > hcs-w13-run.txt 2>&1
echo done: hcs-w13-run.txt, hcs-w13-out\ (view-measure.txt: the RDP window, fastview-measure.txt: the fast view)
:end
pause
