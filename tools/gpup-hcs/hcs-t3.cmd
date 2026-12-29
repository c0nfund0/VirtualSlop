@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem vTPM guest state files, read only (docs/GPUP_PLAN.md 6.11): with the
rem newer vmgs-mok, dump shows each v3 file's name and its bits per byte,
rem so it tells whether the vTPM's own state (TPM_NVRAM) is stored in the
rem clear or encrypted inside the unencrypted file. Run with the VMs off
rem (no elevation needed):
rem     hcs-t3.cmd [FILE.vmgs ...]
rem default: G:\VSlopVM\ubuntutest\ubuntu-gpup-t1.vmgs and every *-tpm.vmgs
rem next to the Windows disk under G:\VSlopVM (hcs-t2's copy).
rem Output: hcs-t3-dump.txt (variable names, sizes, certificate subjects).
setlocal
cd /d "%~dp0"
if not exist vmgs-mok.exe (echo vmgs-mok.exe is missing in this folder & goto :end)
echo %DATE% %TIME% hcs-t3 > hcs-t3-dump.txt
if not "%~1"=="" goto :args
for %%F in ("G:\VSlopVM\ubuntutest\ubuntu-gpup-t1.vmgs") do if exist %%F call :one %%F
for /r "G:\VSlopVM" %%F in (*-tpm.vmgs) do call :one "%%F"
goto :done
:args
if "%~1"=="" goto :done
call :one "%~1"
shift
goto :args
:one
echo ==== %~1 >> hcs-t3-dump.txt
vmgs-mok.exe dump "%~1" >> hcs-t3-dump.txt 2>&1
goto :eof
:done
type hcs-t3-dump.txt
echo saved in hcs-t3-dump.txt
:end
if not defined VSLOP_NOPAUSE pause
