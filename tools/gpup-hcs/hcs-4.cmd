@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Option C, step 3 again with the guest output fixed (docs/GPUP_PLAN.md
rem C.8/C.9): run from an ELEVATED prompt, in the folder with
rem gpup_hcs_probe.exe, bzImage-hcs and initramfs-hcs.gz. Results go to
rem hcs-4a-linux.txt and hcs-4b-cuda.txt next to this file. Paths under
rem the user profile are printed as %%USERPROFILE%%.
cd /d "%~dp0"
echo == 4a Linux guest, GPU added after start: adapters via /dev/dxg
gpup_hcs_probe.exe linux bzImage-hcs initramfs-hcs.gz --seconds 120 > hcs-4a-linux.txt 2>&1
echo == 4b the same plus the host's NVIDIA WSL libraries: nvidia-smi and CUDA work
set NVSTORE=
for /f "delims=" %%d in ('powershell -NoProfile -Command "$v = Get-CimInstance Win32_VideoController | Where-Object { $_.Name -like '*NVIDIA*' } | Select-Object -First 1; Split-Path (($v.InstalledDisplayDrivers -split ',')[0])"') do set NVSTORE=%%d
if "%NVSTORE%"=="" (echo no NVIDIA driver store folder found & goto :end)
gpup_hcs_probe.exe linux bzImage-hcs initramfs-hcs.gz --seconds 300 --wsl-libs C:\Windows\System32\lxss\lib --nv-store "%NVSTORE%" > hcs-4b-cuda.txt 2>&1
:end
echo done: hcs-4a-linux.txt hcs-4b-cuda.txt
pause
