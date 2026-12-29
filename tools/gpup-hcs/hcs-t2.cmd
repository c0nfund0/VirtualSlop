@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Virtual TPM in the Windows 11 HCS VM, research run (docs/GPUP_PLAN.md
rem 6.11): run 21's machine with SecuritySettings EnableTpm + Isolation
rem "GuestStateOnly" (what NanaBox and appsandbox send). The guest's logon
rem task reports Get-Tpm in secureboot.txt (hcs-t2-out\); vmgs-mok dumps
rem the guest state before and after (hcs-t2-dump-0.txt, -1.txt).
rem It uses COPIES of the state: disk-tpm.vmgs (made once from disk.vmgs,
rem then kept, so the vTPM keeps its state between runs) and disk-tpm.vmrs;
rem disk.vmgs itself is never written. The disk files are not re-put
rem (run 21's are in the disk already).
rem Note: a Windows that sees a TPM may turn on device encryption
rem (BitLocker) by itself; its key is then sealed to this vTPM, and booting
rem the disk again WITHOUT the TPM (hcs-w21.cmd) asks for the recovery key
rem (in your Microsoft account, or manage-bde -protectors -get C: inside).
rem ELEVATED prompt in this folder, the VM not running:
rem     hcs-t2.cmd PATH\disk.vdi     (or the converted .vhd, as hcs-w21.cmd)
rem 20 minutes at most; the live window shows it (log in to get the report).
setlocal
if not defined VSLOP_VIEW_FLAGS set "VSLOP_VIEW_FLAGS=--events on"
if not defined VSLOP_FAST_FLAGS set "VSLOP_FAST_FLAGS=--automark 500"
cd /d "%~dp0"
if "%~1"=="" (echo usage: hcs-t2.cmd PATH\disk.vdi & goto :end)
set "VHD=%~f1"
if /i "%~x1"==".vdi" set "VHD=%~dp1w11-gpup.vhd"
if /i "%~x1"==".vdi" if exist "%~dp1disk.vhd" set "VHD=%~dp1disk.vhd"
if /i not "%VHD:~-4%"==".vhd" (echo give the converted .vhd or disk.vdi & goto :end)
if not exist "%VHD%" (echo no %VHD%: run hcs-w1.cmd first, it makes the copy & goto :end)
if not exist gpup_hcs_view.exe (echo gpup_hcs_view.exe is missing in this folder & goto :end)
if not exist vmgs-mok.exe (echo vmgs-mok.exe is missing in this folder & goto :end)
if not exist hcs-w21-in\ (echo hcs-w21-in\ is missing in this folder & goto :end)
for %%I in ("%VHD%") do (set "VMGS0=%%~dpnI.vmgs" & set "VMGS=%%~dpnI-tpm.vmgs" & set "VMRS=%%~dpnI-tpm.vmrs")
if not exist "%VMGS%" if exist "%VMGS0%" (copy /y "%VMGS0%" "%VMGS%" >nul && echo made %VMGS% from %VMGS0%)
echo guest state with the vTPM: %VMGS%
vmgs-mok.exe dump "%VMGS%" > hcs-t2-dump-0.txt 2>&1
type nul > hcs-t2-com.txt
gpup_hcs_probe.exe vmms-cert check
echo booting with a vTPM and the live window; log in hcs-t2-run.txt, output in hcs-t2-out\ (up to 20 minutes) ...
gpup_hcs_probe.exe windows "%VHD%" --gpu mirror --seconds 1200 --cpus 8 --memory 8192 --view --one-window --out hcs-t2-out --in hcs-w21-in --com-in hcs-t2-com.txt --secure-boot --guest-state "%VMGS%" --runtime-state "%VMRS%" --tpm > hcs-t2-run.txt 2>&1
echo exit code %ERRORLEVEL%
vmgs-mok.exe dump "%VMGS%" > hcs-t2-dump-1.txt 2>&1
echo done: hcs-t2-run.txt, hcs-t2-out\secureboot*.txt (TpmPresent), hcs-t2-dump-0/1.txt
:end
if not defined VSLOP_NOPAUSE pause
