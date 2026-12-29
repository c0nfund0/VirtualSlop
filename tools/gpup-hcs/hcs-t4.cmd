@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem The vTPM's guest state protected (docs/GPUP_PLAN.md 6.12), on a COPY of
rem run t1's ubuntu-gpup-t1.vmgs (ubuntu-gpup-t4.vmgs; the original is only
rem read):
rem  1. protect --check, protect, protect --check: the copy owner-only
rem     (you, SYSTEM, VM accounts).
rem  2. seal with the TPM key VirtualSlop-VMGS-ubuntu-gpup (made on first
rem     use; the plain copy kept), unseal into ubuntu-gpup-t4-back.vmgs,
rem     fc /b: the same bytes.
rem  3. seal --remove-plain, unseal: the copy comes back from the TPM-sealed
rem     file alone.
rem  4. boot it with --tpm (5 minutes, no live window): the guest report's
rem     TPM section (resetCount one more than t1's boot 2) and dxgkrnl show
rem     the vTPM state and MokList came through; the probe makes the state
rem     files owner-only before the start ("[protect]" lines).
rem  5. seal --remove-plain again (the VM off): only ubuntu-gpup-t4.vmgs.vsenc
rem     stays, as the product would leave it.
rem ELEVATED prompt in this folder (step 4), the vslop VM SHUT DOWN:
rem     hcs-t4.cmd [PATH\disk.vdi]      (default G:\VSlopVM\ubuntutest\disk.vdi)
rem Output: hcs-t4.txt, hcs-t4-run.txt, hcs-t4-out\linux-report.txt
setlocal
cd /d "%~dp0"
set "VDI=%~f1"
if "%~1"=="" set "VDI=G:\VSlopVM\ubuntutest\disk.vdi"
for %%I in ("%VDI%") do set "VD=%%~dpI"
if "%VD:~-1%"=="\" set "VD=%VD:~0,-1%"
set "VHD=%VD%\ubuntu-gpup.vhd"
set "SRC=%VD%\ubuntu-gpup-t1.vmgs"
set "GS=%VD%\ubuntu-gpup-t4.vmgs"
set "RS=%VD%\ubuntu-gpup-t4.vmrs"
set "KD=%VD%\ubuntu-gpup-tpm"
set "KEY=ubuntu-gpup"
if not exist vmgs-mok.exe (echo vmgs-mok.exe is missing in this folder & goto :end)
if not exist "%SRC%" (echo no %SRC%: run hcs-t1 first & goto :end)
if not exist "%KD%\MOK-TPM.der" (echo no %KD%\MOK-TPM.der: run hcs-u6 first & goto :end)
if not exist hcs-u6-in\ (echo no hcs-u6-in\: run hcs-u6 first & goto :end)
del /q "%GS%" "%GS%.vsenc" "%VD%\ubuntu-gpup-t4-back.vmgs" "%RS%" 2>nul
copy /y "%SRC%" "%GS%" >nul || (echo could not copy %SRC% & goto :end)
echo %DATE% %TIME% hcs-t4 > hcs-t4.txt
echo == 1. protect >> hcs-t4.txt
vmgs-mok.exe protect "%GS%" --check >> hcs-t4.txt 2>&1
vmgs-mok.exe protect "%GS%" >> hcs-t4.txt 2>&1
echo protect exit code %ERRORLEVEL% >> hcs-t4.txt
vmgs-mok.exe protect "%GS%" --check >> hcs-t4.txt 2>&1
echo == 2. seal, unseal elsewhere, compare >> hcs-t4.txt
vmgs-mok.exe seal "%GS%" %KEY% >> hcs-t4.txt 2>&1
if errorlevel 1 (type hcs-t4.txt & echo seal FAILED: stopped, the copy is untouched & goto :end)
vmgs-mok.exe unseal "%GS%.vsenc" "%VD%\ubuntu-gpup-t4-back.vmgs" >> hcs-t4.txt 2>&1
fc /b "%GS%" "%VD%\ubuntu-gpup-t4-back.vmgs" >nul && (echo the unsealed copy is equal >> hcs-t4.txt) || (echo THE UNSEALED COPY DIFFERS >> hcs-t4.txt)
vmgs-mok.exe protect "%VD%\ubuntu-gpup-t4-back.vmgs" --check >> hcs-t4.txt 2>&1
echo == 3. seal --remove-plain, unseal >> hcs-t4.txt
vmgs-mok.exe seal "%GS%" %KEY% --remove-plain >> hcs-t4.txt 2>&1
if exist "%GS%" (echo the plain file is still there >> hcs-t4.txt)
vmgs-mok.exe unseal "%GS%.vsenc" >> hcs-t4.txt 2>&1
if not exist "%GS%" (type hcs-t4.txt & echo UNSEAL FAILED: %GS%.vsenc and ubuntu-gpup-t4-back.vmgs are kept & goto :end)
fc /b "%GS%" "%VD%\ubuntu-gpup-t4-back.vmgs" >nul && (echo back from the sealed file alone: equal >> hcs-t4.txt) || (echo BACK FROM THE SEALED FILE: DIFFERS >> hcs-t4.txt)
type hcs-t4.txt
echo == 4. boot with the vTPM (5 minutes) ...
gpup_hcs_probe.exe linux-vhd "%VHD%" --gpu mirror --seconds 300 --cpus 8 --memory 8192 --secure-boot --guest-state "%GS%" --runtime-state "%RS%" --tpm --sign-key %KEY% --sign-cert "%KD%\MOK-TPM.der" --out hcs-t4-out --in hcs-u6-in > hcs-t4-run.txt 2>&1
echo boot exit code %ERRORLEVEL% >> hcs-t4.txt
findstr /c:"[protect]" hcs-t4-run.txt >> hcs-t4.txt
echo == 5. seal --remove-plain >> hcs-t4.txt
vmgs-mok.exe seal "%GS%" %KEY% --remove-plain >> hcs-t4.txt 2>&1
type hcs-t4.txt
echo done: hcs-t4.txt, hcs-t4-run.txt, hcs-t4-out\ (TPM section: resetCount)
:end
if not defined VSLOP_NOPAUSE pause
