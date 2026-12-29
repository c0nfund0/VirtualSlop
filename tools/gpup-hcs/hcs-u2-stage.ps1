# SPDX-License-Identifier: GPL-3.0-or-later
# hcs-u2-stage.ps1 GUESTDIR (docs/GPUP_PLAN.md 6.2): copies this host's WSL
# and NVIDIA libraries into GUESTDIR\wsl for vslop-gpup-prep.sh in the
# guest, in WSL's layout: wsl\lib = C:\Windows\System32\lxss\lib, then
# WSL's packaged lib folder (libdxcore.so, libd3d12*.so; it wins);
# wsl\drivers\<folder> = the NVIDIA driver store folder's *.so*, *.bin and
# files without an extension (as gpup_hcs_probe --nv-store). Uses
# hcs-find.ps1 next to it. Reads system folders only; writes GUESTDIR\wsl.
param([Parameter(Mandatory = $true)][string]$GuestDir)
$ErrorActionPreference = 'Stop'
$find = Join-Path $PSScriptRoot 'hcs-find.ps1'
$out = Join-Path $GuestDir 'wsl'
if (Test-Path $out) { Remove-Item -Recurse -Force $out }
$lib = New-Item -ItemType Directory -Force (Join-Path $out 'lib')
$libs = @(& powershell -NoProfile -ExecutionPolicy Bypass -File $find libs)
$nv = (& powershell -NoProfile -ExecutionPolicy Bypass -File $find nv) | Select-Object -First 1
if (-not $libs -or -not $nv) { throw "WSL library folders ($libs) or the NVIDIA driver store folder ($nv) not found" }
foreach ($d in $libs) {
    "lib folder $d"
    Get-ChildItem $d -File | Copy-Item -Destination $lib -Force
}
"NVIDIA driver store folder $nv"
$drv = New-Item -ItemType Directory -Force (Join-Path $out ('drivers\' + (Split-Path $nv -Leaf)))
Get-ChildItem $nv -File | Where-Object {
    $_.Name -like '*.so*' -or $_.Extension -eq '.bin' -or $_.Extension -eq ''
} | Copy-Item -Destination $drv -Force
$n = (Get-ChildItem $out -Recurse -File | Measure-Object -Sum Length)
"staged {0} files, {1:N0} MB in {2}" -f $n.Count, ($n.Sum / 1MB), $out
