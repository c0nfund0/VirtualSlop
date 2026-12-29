# SPDX-License-Identifier: GPL-3.0-or-later
# gpup-driverstore.ps1 - GPU-PV setup helper, run on the Windows HOST
# (docs/GPUP_SETUP.md). Read-only: it finds the display driver package of
# the GPU that backs the vGPU and PRINTS the copy commands; it copies
# nothing and changes nothing.
#
#   powershell -ExecutionPolicy Bypass -File gpup-driverstore.ps1 [-Name "RTX 3080"] [-ShareDir D:\vslop-share] [-GuestShare Z:]
#
# -Name:       part of the adapter name (default: the first NVIDIA adapter)
# -ShareDir:   the host folder given to the guest with -share
# -GuestShare: where the guest sees that folder
param(
    [string]$Name = "NVIDIA",
    [string]$ShareDir = "C:\vslop-share",
    [string]$GuestShare = "Z:"
)
$ErrorActionPreference = "Stop"

$gpu = Get-CimInstance Win32_VideoController | Where-Object { $_.Name -like "*$Name*" } | Select-Object -First 1
if (-not $gpu) { Write-Host "No display adapter whose name contains '$Name'."; exit 1 }
Write-Host "Adapter:   $($gpu.Name)"
Write-Host "Instance:  $($gpu.PNPDeviceID)"

# The driver's registry key (Control\Class\{4d36e968-...}\NNNN) names the
# user-mode driver files, which live in the package's FileRepository folder.
$drvKey = (Get-PnpDeviceProperty -InstanceId $gpu.PNPDeviceID -KeyName 'DEVPKEY_Device_Driver').Data
$reg = Get-ItemProperty -Path "HKLM:\SYSTEM\CurrentControlSet\Control\Class\$drvKey"
Write-Host "Driver:    $($reg.DriverDesc) $($reg.DriverVersion), $($reg.InfPath)"
$umd = @($reg.UserModeDriverName) | Where-Object { $_ -like "*\FileRepository\*" } | Select-Object -First 1
if (-not $umd) { Write-Host "The driver key names no user-mode driver in the DriverStore; look for the folder by hand:"
                 Get-ChildItem "$env:SystemRoot\System32\DriverStore\FileRepository" -Directory -Filter "nv*.inf_amd64_*" | ForEach-Object { "  $($_.FullName)" }
                 exit 1 }
$pkg = Split-Path -Parent $umd
$pkgName = Split-Path -Leaf $pkg
Write-Host "Package:   $pkg"

# Files the package installed outside the DriverStore (System32, SysWOW64):
# the guest needs them in the same place. The package's .inf names every
# file it copies; those of them present in System32 / SysWOW64 are taken.
# (A WMI query of the driver's files, Win32_PnPSignedDriverCIMDataFile,
# took minutes on the owner's host.)
$names = @{}
Get-ChildItem -Path $pkg -Filter *.inf | ForEach-Object {
    Select-String -Path $_.FullName -Pattern '[A-Za-z0-9_\-\.]+\.(dll|exe|json|bin)\b' -AllMatches |
        ForEach-Object { $_.Matches } | ForEach-Object { $names[$_.Value.ToLower()] = 1 }
}
$extra = @()
foreach ($n in $names.Keys) {
    foreach ($dir in @("$env:SystemRoot\System32", "$env:SystemRoot\SysWOW64")) {
        $f = Join-Path $dir $n
        if (Test-Path -LiteralPath $f -PathType Leaf) { $extra += $f }
    }
}
$extra = $extra | Sort-Object -Unique
Write-Host "Outside the DriverStore: $($extra.Count) file(s) named in the package's .inf"

Write-Host ""
Write-Host "1. On the host (copies into the share; run these yourself):"
Write-Host "   New-Item -ItemType Directory -Force '$ShareDir\gpup\HostDriverStore\FileRepository' | Out-Null"
Write-Host "   Copy-Item -Recurse -Force '$pkg' '$ShareDir\gpup\HostDriverStore\FileRepository\'"
foreach ($f in $extra) {
    $sub = if ($f -like "*\SysWOW64\*") { "SysWOW64" } else { "System32" }
    Write-Host "   New-Item -ItemType Directory -Force '$ShareDir\gpup\$sub' | Out-Null; Copy-Item -Force '$f' '$ShareDir\gpup\$sub\'"
}
Write-Host ""
Write-Host "2. In the guest, as administrator (the vslop window's share is $GuestShare):"
Write-Host "   New-Item -ItemType Directory -Force C:\Windows\System32\HostDriverStore\FileRepository | Out-Null"
Write-Host "   Copy-Item -Recurse -Force '$GuestShare\gpup\HostDriverStore\FileRepository\$pkgName' C:\Windows\System32\HostDriverStore\FileRepository\"
if ($extra) {
    Write-Host "   Copy-Item -Force '$GuestShare\gpup\System32\*' C:\Windows\System32\"
    if ($extra | Where-Object { $_ -like "*\SysWOW64\*" }) { Write-Host "   Copy-Item -Force '$GuestShare\gpup\SysWOW64\*' C:\Windows\SysWOW64\" }
}
Write-Host ""
Write-Host "Then restart the guest. vslop's log names the same package: 'driver store folder \"$pkgName\"'."
