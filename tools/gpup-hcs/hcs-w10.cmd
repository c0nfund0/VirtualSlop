@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Option C step 5b, run 10 (docs/GPUP_PLAN.md 5.16): the converted Windows 11 disk with
rem GPU-P (Mirror) and a live window on its screen (gpup_hcs_view.exe:
rem keyboard and mouse go to the VM; no guest software, works on Home).
rem Run from an ELEVATED prompt in this folder, the VM not running:
rem     hcs-w10.cmd PATH\disk.vdi     (or PATH\w11-gpup.vhd, the copy hcs-w1 made)
rem It boots the copy w11-gpup.vhd for up to 15 minutes: log hcs-w10-run.txt;
rem screenshots, reports and view-measure.txt (what the window showed, per
rem second) in hcs-w10-out\; hcs-w10-in\ is served to the guest at each boot
rem (gpup-logon.ps1 updates itself from it); lines appended to
rem hcs-w10-com.txt go to SAC, "!stop" shuts the VM down. Closing the live
rem window does not stop the VM; gpup_hcs_view.exe can be started again by
rem hand with the pipe name from hcs-w10-run.txt. If the window ends, the
rem log says so with its exit code and it is started once more
rem (view-measure-2.txt).
rem Viewer variants without a rebuild: set VSLOP_VIEW_FLAGS before running,
rem e.g.  set VSLOP_VIEW_FLAGS=--events on --diag
rem Default here: --events on. Two windows open: the RDP one (works from
rem the boot screen on, also UAC/logon) and the fast view (raw frames from
rem vslop-screen.exe in the guest, after logon; fastview-measure.txt). The basic session needs the VM
rem worker's TLS certificate (hcs-cert.cmd); the log starts with a check.
rem Run 10: the fast view presents with a D3D11 flip swap chain the moment a
rem frame is in, and measures input to picture: each click or key press
rem sends a mark, fastview-measure.txt has per second "input -> picture":
rem replayed in the guest, frame arrived, presented (min/avg/max). Click
rem or type in the fast view for a minute (e.g. open the Start menu, type
rem in Notepad), then do the same in the RDP window to compare by feel.
rem Fast view options: set VSLOP_FAST_FLAGS, default "--automark 500"
rem (a mark every 500 ms without input too); "--present gdi" is run 9's way.
setlocal
if not defined VSLOP_VIEW_FLAGS set "VSLOP_VIEW_FLAGS=--events on"
if not defined VSLOP_FAST_FLAGS set "VSLOP_FAST_FLAGS=--automark 500"
cd /d "%~dp0"
if "%~1"=="" (echo usage: hcs-w10.cmd PATH\disk.vdi & goto :end)
set "VHD=%~f1"
if /i "%~x1"==".vdi" set "VHD=%~dp1w11-gpup.vhd"
if /i not "%VHD:~-4%"==".vhd" (echo give disk.vdi or the converted w11-gpup.vhd & goto :end)
if not exist "%VHD%" (echo no %VHD%: run hcs-w1.cmd first, it makes the copy & goto :end)
if defined VSLOP_VIEW_FLAGS echo live window options: %VSLOP_VIEW_FLAGS%
if defined VSLOP_FAST_FLAGS echo fast view options: %VSLOP_FAST_FLAGS%
if not exist gpup_hcs_view.exe (echo gpup_hcs_view.exe is missing in this folder & goto :end)
echo booting the copy %VHD% (disk.vdi itself is never used)
type nul > hcs-w10-com.txt
gpup_hcs_probe.exe vmms-cert check
echo booting with the live window; log in hcs-w10-run.txt, output in hcs-w10-out\ (up to 15 minutes) ...
gpup_hcs_probe.exe windows "%VHD%" --gpu mirror --seconds 900 --view --fast-view --out hcs-w10-out --in hcs-w10-in --com-in hcs-w10-com.txt > hcs-w10-run.txt 2>&1
echo done: hcs-w10-run.txt, hcs-w10-out\ (view-measure.txt: the RDP window, fastview-measure.txt: the fast view)
:end
pause
