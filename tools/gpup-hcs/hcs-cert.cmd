@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem The TLS certificate the VM worker's basic-session RDP server needs
rem (docs/GPUP_PLAN.md 5.14). Without one, the live window's every
rem connection ends at once with disconnect reason 4. Hyper-V's management
rem service makes one; a host that only runs HCS VMs may have none.
rem From an ELEVATED prompt in this folder:
rem     hcs-cert.cmd check     list them (read only)
rem     hcs-cert.cmd create    add one: a persistent host change (a
rem                            self-signed certificate "VirtualSlop HCS basic
rem                            session" in the computer's Personal store, its
rem                            key readable by the virtual machines group)
rem     hcs-cert.cmd remove    delete ours again
setlocal
cd /d "%~dp0"
if "%~1"=="" (echo usage: hcs-cert.cmd check^|create^|remove & goto :end)
gpup_hcs_probe.exe vmms-cert %1
if /i not "%~1"=="check" gpup_hcs_probe.exe vmms-cert check
:end
pause
