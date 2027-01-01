@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Virtual TPM in the Ubuntu HCS VM, research run (docs/GPUP_PLAN.md 6.11).
rem What it finds out: does HCS give the guest a TPM 2.0 with only
rem SecuritySettings EnableTpm + Isolation "GuestStateOnly" (what NanaBox and
rem appsandbox send), what that does to the .vmgs (still readable? new
rem device states? encrypted?), whether vmgs-mok add still works on it, and
rem whether the vTPM's state survives that write (TPM2_ReadClock's
rem resetCount in the guest report goes up by one per boot when it is kept).
rem Steps, on COPIES only (run u5's backup is never written):
rem  1. ubuntu-gpup-t1.vmgs = fresh copy of ubuntu-gpup-u5-backup.vmgs,
rem     ubuntu-gpup-t1.vmrs made new; dump -> hcs-t1-dump-0.txt
rem  2. boot 1 with --tpm (10 minutes, no live window); dump -> -1.txt
rem     (if HCS refuses the old file with a TPM: once more with a new empty
rem     ubuntu-gpup-t1-fresh.vmgs, then Secure Boot finds no MokList)
rem  3. vmgs-mok add MOK-TPM.der into it -> hcs-t1-add.txt
rem  4. boot 2 with --tpm; dump -> -2.txt
rem Needs run u6 first (the VHD, the backup, ubuntu-gpup-tpm\MOK-TPM.der,
rem hcs-u6-in\). ELEVATED prompt, the vslop VM SHUT DOWN:
rem     hcs-t1.cmd [PATH\disk.vdi]      (default G:\VSlopVM\ubuntutest\disk.vdi)
rem Output: hcs-t1-*.txt, hcs-t1-out-1\ and hcs-t1-out-2\ (linux-report.txt,
rem section "TPM").
setlocal
cd /d "%~dp0"
set "VDI=%~f1"
if "%~1"=="" set "VDI=G:\VSlopVM\ubuntutest\disk.vdi"
for %%I in ("%VDI%") do set "VD=%%~dpI"
if "%VD:~-1%"=="\" set "VD=%VD:~0,-1%"
set "VHD=%VD%\ubuntu-gpup.vhd"
set "BK=%VD%\ubuntu-gpup-u5-backup.vmgs"
set "GS=%VD%\ubuntu-gpup-t1.vmgs"
set "RS=%VD%\ubuntu-gpup-t1.vmrs"
set "KD=%VD%\ubuntu-gpup-tpm"
set "KEY=ubuntu-gpup"
if not exist vmgs-mok.exe (echo vmgs-mok.exe is missing in this folder & goto :end)
if not exist "%VHD%" (echo no %VHD%: run hcs-u6.cmd first & goto :end)
if not exist "%BK%" (echo no %BK%: run hcs-u6.cmd first & goto :end)
if not exist "%KD%\MOK-TPM.der" (echo no %KD%\MOK-TPM.der: run hcs-u6.cmd first & goto :end)
if not exist hcs-u6-in\ (echo no hcs-u6-in\: run hcs-u6.cmd first & goto :end)
copy /y "%BK%" "%GS%" >nul || (echo could not copy %BK% & goto :end)
del /q "%GS%.before-mok" "%RS%" 2>nul
set "SIGN=--sign-key %KEY% --sign-cert "%KD%\MOK-TPM.der""
vmgs-mok.exe dump "%GS%" > hcs-t1-dump-0.txt 2>&1
echo boot 1 with a vTPM (10 minutes) ...
gpup_hcs_probe.exe linux-vhd "%VHD%" --gpu mirror --seconds 600 --cpus 8 --memory 8192 --secure-boot --guest-state "%GS%" --runtime-state "%RS%" --tpm %SIGN% --out hcs-t1-out-1 --in hcs-u6-in > hcs-t1-run-1.txt 2>&1
set "RC=%ERRORLEVEL%"
echo boot 1 exit code %RC%
findstr /r /c:"HcsStartComputeSystem  *hr=0x00000000" hcs-t1-run-1.txt >nul && goto :after1
echo HCS did not start the VM with the old file and a vTPM: once more with a new empty guest state file
set "GS=%VD%\ubuntu-gpup-t1-fresh.vmgs"
del /q "%GS%" "%RS%" 2>nul
gpup_hcs_probe.exe linux-vhd "%VHD%" --gpu mirror --seconds 600 --cpus 8 --memory 8192 --secure-boot --guest-state "%GS%" --runtime-state "%RS%" --tpm %SIGN% --out hcs-t1-out-1f --in hcs-u6-in > hcs-t1-run-1f.txt 2>&1
echo boot 1 (fresh) exit code %ERRORLEVEL%
:after1
vmgs-mok.exe dump "%GS%" > hcs-t1-dump-1.txt 2>&1
vmgs-mok.exe add "%GS%" "%KD%\MOK-TPM.der" > hcs-t1-add.txt 2>&1
echo add exit code %ERRORLEVEL% >> hcs-t1-add.txt
type hcs-t1-add.txt
echo boot 2 with the vTPM, after the write (10 minutes) ...
gpup_hcs_probe.exe linux-vhd "%VHD%" --gpu mirror --seconds 600 --cpus 8 --memory 8192 --secure-boot --guest-state "%GS%" --runtime-state "%RS%" --tpm %SIGN% --out hcs-t1-out-2 --in hcs-u6-in > hcs-t1-run-2.txt 2>&1
echo boot 2 exit code %ERRORLEVEL%
vmgs-mok.exe dump "%GS%" > hcs-t1-dump-2.txt 2>&1
echo done: hcs-t1-dump-0/1/2.txt, hcs-t1-add.txt, hcs-t1-run-*.txt, hcs-t1-out-*\linux-report.txt
:end
if not defined VSLOP_NOPAUSE pause
