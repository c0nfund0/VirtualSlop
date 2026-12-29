@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Option C, Linux guest (docs/GPUP_PLAN.md 6.9): shows what is in a guest
rem state file: headers, file table, the UEFI variables (MokList's
rem certificates by subject). Version 1 files (Hyper-V's own worker) too.
rem Only reads; the files may be in use.
rem     hcs-u5-dump.cmd               the enrolled G:\VSlopVM\ubuntutest\ubuntu-gpup.vmgs
rem                                   -> vmgs-dump-enrolled.txt, and
rem                                   ubuntu-gpup-auto.vmgs -> vmgs-dump-auto.txt
rem     hcs-u5-dump.cmd FILE.vmgs     -> vmgs-dump.txt
setlocal
cd /d "%~dp0"
if not exist vmgs-mok.exe (echo vmgs-mok.exe is missing in this folder & goto :end)
if not "%~1"=="" (
    vmgs-mok.exe dump "%~1" > vmgs-dump.txt 2>&1
    type vmgs-dump.txt
    echo saved in vmgs-dump.txt
    goto :end
)
set "VD=G:\VSlopVM\ubuntutest"
vmgs-mok.exe dump "%VD%\ubuntu-gpup.vmgs" > vmgs-dump-enrolled.txt 2>&1
vmgs-mok.exe dump "%VD%\ubuntu-gpup-auto.vmgs" > vmgs-dump-auto.txt 2>&1
echo saved in vmgs-dump-enrolled.txt and vmgs-dump-auto.txt
:end
pause
