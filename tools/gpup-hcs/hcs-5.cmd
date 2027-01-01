@echo off
rem SPDX-License-Identifier: GPL-3.0-or-later
rem Option C, step 3b with diagnostics (docs/GPUP_PLAN.md C.10): run from
rem an ELEVATED prompt, in the folder with gpup_hcs_probe.exe, bzImage-hcs
rem and initramfs-hcs.gz. Results: hcs-5-nvstore.txt (the NVIDIA driver
rem store folders and their Linux files) and hcs-5b-cuda.txt.
cd /d "%~dp0"
powershell -NoProfile -Command "$v = Get-CimInstance Win32_VideoController | Where-Object { $_.Name -like '*NVIDIA*' }; 'InstalledDisplayDrivers folders:'; ($v.InstalledDisplayDrivers -split ',' | ForEach-Object { Split-Path $_ } | Sort-Object -Unique); 'Folders with libcuda.so.1.1:'; Get-ChildItem C:\Windows\System32\DriverStore\FileRepository\*\libcuda.so.1.1 | ForEach-Object { $_.Directory.FullName + '  ' + $_.LastWriteTime }; 'lxss\lib:'; Get-ChildItem C:\Windows\System32\lxss\lib | ForEach-Object { $_.Name + '  ' + $_.Length }" > hcs-5-nvstore.txt 2>&1
set NVSTORE=
for /f "delims=" %%d in ('powershell -NoProfile -Command "$v = Get-CimInstance Win32_VideoController | Where-Object { $_.Name -like '*NVIDIA*' } | Select-Object -First 1; $dirs = $v.InstalledDisplayDrivers -split ',' | ForEach-Object { Split-Path $_ } | Sort-Object -Unique; $d = $dirs | Where-Object { Test-Path (Join-Path $_ 'libcuda.so.1.1') } | Select-Object -First 1; if (-not $d) { $d = (Get-ChildItem C:\Windows\System32\DriverStore\FileRepository\*\libcuda.so.1.1 | Sort-Object LastWriteTime | Select-Object -Last 1).Directory.FullName }; $d"') do set NVSTORE=%%d
echo NVIDIA driver store folder: %NVSTORE%
echo chosen: %NVSTORE% >> hcs-5-nvstore.txt
if "%NVSTORE%"=="" (echo no NVIDIA driver store folder found & goto :end)
gpup_hcs_probe.exe linux bzImage-hcs initramfs-hcs.gz --seconds 300 --wsl-libs C:\Windows\System32\lxss\lib --nv-store "%NVSTORE%" > hcs-5b-cuda.txt 2>&1
:end
echo done: hcs-5-nvstore.txt hcs-5b-cuda.txt
pause
