# SPDX-License-Identifier: GPL-3.0-or-later
# hcs-w0.ps1 - option C step 5 on the HOST, not elevated (docs/GPUP_PLAN.md):
# fills SHARE\gpup-win with what gpup-win-prep.cmd needs inside the Windows
# 11 test VM:
#   - the guest files from this folder: gpup-win-prep.cmd/.ps1,
#     gpup-logon.ps1, hvshot.exe, d3dspin.exe
#   - hostdrv\FileRepository\<package>: the host's NVIDIA display driver
#     package (the folder the adapter's user-mode driver lives in), and
#     hostdrv\System32 / hostdrv\SysWOW64: the nv* files the package's .inf
#     names that are in the host's System32 / SysWOW64 (nvapi64.dll ...)
# Only reads the driver store; writes only below SHARE\gpup-win.
#   powershell -ExecutionPolicy Bypass -File hcs-w0.ps1 [-Share DIR] [-Name "RTX 3080"]
param(
    [string]$Share = (Join-Path $PSScriptRoot '..\win11-out\share'),
    [string]$Name = 'NVIDIA'
)
$ErrorActionPreference = 'Stop'
$Share = [IO.Path]::GetFullPath($Share)
if (-not (Test-Path $Share)) { Write-Host "no folder $Share (give -Share)"; exit 1 }
$out = Join-Path $Share 'gpup-win'
New-Item -ItemType Directory -Force $out | Out-Null

foreach ($f in 'gpup-win-prep.cmd', 'gpup-win-prep.ps1', 'gpup-logon.ps1', 'hvshot.exe', 'd3dspin.exe') {
    $src = Join-Path $PSScriptRoot $f
    if (-not (Test-Path $src)) { Write-Host "missing $f next to this script"; exit 1 }
    Copy-Item -Force $src $out
}

$gpu = Get-CimInstance Win32_VideoController | Where-Object { $_.Name -like "*$Name*" } | Select-Object -First 1
if (-not $gpu) { Write-Host "no display adapter named *$Name*"; exit 1 }
$drvKey = (Get-PnpDeviceProperty -InstanceId $gpu.PNPDeviceID -KeyName 'DEVPKEY_Device_Driver').Data
$reg = Get-ItemProperty -Path "HKLM:\SYSTEM\CurrentControlSet\Control\Class\$drvKey"
$umd = @($reg.UserModeDriverName) | Where-Object { $_ -like '*\FileRepository\*' } | Select-Object -First 1
if (-not $umd) { Write-Host 'the driver names no user-mode driver in the driver store'; exit 1 }
$pkg = Split-Path -Parent $umd
$pkgName = Split-Path -Leaf $pkg
Write-Host "adapter: $($gpu.Name), driver $($reg.DriverVersion)"
Write-Host "package: $pkgName"

$hd = Join-Path $out 'hostdrv'
if (Test-Path $hd) { Remove-Item $hd -Recurse -Force }
$dst = Join-Path $hd "FileRepository\$pkgName"
robocopy $pkg $dst /E /R:1 /W:1 /NFL /NDL /NJH /NJS /NP | Out-Null
if ($LASTEXITCODE -ge 8) { Write-Host "copying the package failed (robocopy $LASTEXITCODE)"; exit 1 }
$mb = [int]((Get-ChildItem $dst -Recurse -File | Measure-Object Length -Sum).Sum / 1MB)
Write-Host "copied the package: $mb MB"

$names = @{}
Get-ChildItem -Path $pkg -Filter *.inf | ForEach-Object {
    Select-String -Path $_.FullName -Pattern '\bnv[A-Za-z0-9_\-\.]*\.(dll|exe|json|bin)\b' -AllMatches |
        ForEach-Object { $_.Matches } | ForEach-Object { $names[$_.Value.ToLower()] = 1 }
}
$n = 0
foreach ($sub in 'System32', 'SysWOW64') {
    foreach ($f in $names.Keys) {
        $p = Join-Path "$env:SystemRoot\$sub" $f
        if (Test-Path -LiteralPath $p -PathType Leaf) {
            New-Item -ItemType Directory -Force (Join-Path $hd $sub) | Out-Null
            Copy-Item -Force -LiteralPath $p (Join-Path $hd $sub)
            $n++
        }
    }
}
Write-Host "copied $n System32/SysWOW64 file(s) the package names"
Write-Host "done: $out (in the guest: Z:\gpup-win\gpup-win-prep.cmd)"
