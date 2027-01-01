@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Option C, step 3 (docs/GPUP_PLAN.md): run from an ELEVATED prompt, in
rem the folder with gpup_hcs_probe.exe, bzImage-hcs and initramfs-hcs.gz.
rem Each run creates one HCS VM that ends with the tool; results go to
rem hcs-3*.txt next to this file.
cd /d "%~dp0"
echo == 3.0 schema versions
gpup_hcs_probe.exe service > hcs-3-service.txt 2>&1
type hcs-3-service.txt
echo == 3.1 GPU in the create document (now with the right schema)
gpup_hcs_probe.exe gpu --gpu-at-create --seconds 15 > hcs-3-gpuatcreate.txt 2>&1
echo == 3a Linux guest, GPU added after start: adapters via /dev/dxg
gpup_hcs_probe.exe linux bzImage-hcs initramfs-hcs.gz --seconds 120 > hcs-3a-linux.txt 2>&1
echo == 3b the same plus the host's NVIDIA WSL libraries: nvidia-smi and CUDA work
set NVSTORE=
for /f "delims=" %%d in ('powershell -NoProfile -Command "$v = Get-CimInstance Win32_VideoController | Where-Object { $_.Name -like '*NVIDIA*' } | Select-Object -First 1; Split-Path (($v.InstalledDisplayDrivers -split ',')[0])"') do set NVSTORE=%%d
echo NVIDIA driver store folder: %NVSTORE%
if "%NVSTORE%"=="" (echo no NVIDIA driver store folder found & goto :end)
gpup_hcs_probe.exe linux bzImage-hcs initramfs-hcs.gz --seconds 240 --wsl-libs C:\Windows\System32\lxss\lib --nv-store "%NVSTORE%" > hcs-3b-cuda.txt 2>&1
:end
echo done: hcs-3-service.txt hcs-3-gpuatcreate.txt hcs-3a-linux.txt hcs-3b-cuda.txt
pause
