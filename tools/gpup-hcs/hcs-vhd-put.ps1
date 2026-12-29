# SPDX-License-Identifier: GPL-3.0-or-later
# hcs-vhd-put.ps1 - host, ELEVATED: copies the files of FROM into
# C:\vslop-gpup of the Windows guest inside VHD (option C step 5,
# docs/GPUP_PLAN.md). Needed once, to put the gpup-logon.ps1 that fetches
# updates over the HvSocket into a disk converted before it existed; later
# updates go through gpup_hcs_probe --in. The VM must not be running.
#   powershell -ExecutionPolicy Bypass -File hcs-vhd-put.ps1 -Vhd X.vhd -From DIR [-VddSet Name=value,...]
# -VddSet (run 20): set elements of the guest's
# C:\VirtualDisplayDriver\vdd_settings.xml (e.g. HardwareCursor=false), so the
# driver reads them at its first start in the next boot.
param([Parameter(Mandatory)][string]$Vhd, [Parameter(Mandatory)][string]$From, [string[]]$VddSet = @())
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
    $vs = Join-Path (Split-Path $target) 'VirtualDisplayDriver\vdd_settings.xml'
    if ($VddSet.Count -and (Test-Path $vs)) {
        $x = [IO.File]::ReadAllText($vs)
        foreach ($kv in $VddSet) {
            $k, $v = $kv -split '=', 2
            $x = $x -replace "<$k>[^<]*</$k>", "<$k>$v</$k>"
            Write-Host "guest's vdd_settings.xml: $k = $v"
        }
        [IO.File]::WriteAllText($vs, $x, (New-Object Text.UTF8Encoding $false))
    }
} finally {
    Dismount-DiskImage -ImagePath $Vhd | Out-Null
    Write-Host "dismounted $Vhd"
}
