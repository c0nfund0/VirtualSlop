@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Option C, step 3b, hcs-7: the driver store *.bin files (nvcubins.bin), cudaprobe without and with strace (docs/GPUP_PLAN.md C.12):
rem run from an ELEVATED prompt, in the folder with gpup_hcs_probe.exe,
rem hcs-find.ps1, bzImage-hcs and initramfs-hcs.gz. Results:
rem hcs-7-libs.txt (where the libraries were found) and hcs-7b-cuda.txt.
setlocal enabledelayedexpansion
cd /d "%~dp0"
set PS=powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0hcs-find.ps1"
%PS% report > hcs-7-libs.txt 2>&1
set LIBARGS=
for /f "delims=" %%d in ('%PS% libs') do set LIBARGS=!LIBARGS! --wsl-libs "%%d"
set NVSTORE=
for /f "delims=" %%d in ('%PS% nv') do set NVSTORE=%%d
echo library folders:!LIBARGS!
echo NVIDIA driver store folder: !NVSTORE!
echo used:!LIBARGS! --nv-store "!NVSTORE!" >> hcs-7-libs.txt
if "!NVSTORE!"=="" (echo no NVIDIA driver store folder found & goto :end)
gpup_hcs_probe.exe linux bzImage-hcs initramfs-hcs.gz --seconds 300 !LIBARGS! --nv-store "!NVSTORE!" > hcs-7b-cuda.txt 2>&1
:end
echo done: hcs-7-libs.txt hcs-7b-cuda.txt
pause
