# SPDX-License-Identifier: GPL-3.0-or-later
# hcs-vhd-put.ps1 - host, ELEVATED: copies the files of FROM into
# C:\vslop-gpup of the Windows guest inside VHD (option C step 5,
# docs/GPUP_PLAN.md). Needed once, to put the gpup-logon.ps1 that fetches
# updates over the HvSocket into a disk converted before it existed; later
# updates go through gpup_hcs_probe --in. The VM must not be running.
#   powershell -ExecutionPolicy Bypass -File hcs-vhd-put.ps1 -Vhd X.vhd -From DIR
param([Parameter(Mandatory)][string]$Vhd, [Parameter(Mandatory)][string]$From)
$ErrorActionPreference = 'Stop'
$Vhd = (Resolve-Path $Vhd).Path
$From = (Resolve-Path $From).Path
$img = Mount-DiskImage -ImagePath $Vhd -PassThru
try {
    Start-Sleep -Seconds 2
    $disk = $img | Get-Disk
    $target = $null
    foreach ($p in ($disk | Get-Partition)) {
        if (-not $p.DriveLetter) { continue }
        $t = "$($p.DriveLetter):\vslop-gpup"
        if (Test-Path $t) { $target = $t; break }
    }
    if (-not $target) { throw "no volume of $Vhd has \vslop-gpup (was gpup-win-prep run in the guest?)" }
    Get-ChildItem $From -File | ForEach-Object {
        Copy-Item -Force $_.FullName $target
        Write-Host "put $($_.Name) ($($_.Length) bytes) into the guest's C:\vslop-gpup"
    }
} finally {
    Dismount-DiskImage -ImagePath $Vhd | Out-Null
    Write-Host "dismounted $Vhd"
}
