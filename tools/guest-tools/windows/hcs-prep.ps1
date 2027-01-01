# SPDX-License-Identifier: GPL-3.0-or-later
# hcs-prep.ps1 - prepares this Windows guest, while it still runs under
# vslop's own engine, for vslop's HCS engine (-engine hcs: the VM run by
# Hyper-V, docs/HCS_ENGINE.md "Preparing the guest"). Run it elevated, or
# through install.cmd -HcsPrep. Safe to run again; changes nothing under
# vslop's own engine that it needs.
#
#  1. BitLocker: with protection on for C: it stops. The HCS VM has another
#     TPM, so the disk would ask for its recovery key at the first start.
#  2. Boot from Hyper-V's synthetic SCSI: the vmbus and storvsc services
#     start at boot (Start = 0, no StartOverride), else Windows stops with
#     INACCESSIBLE_BOOT_DEVICE under HCS.
#  3. Hibernation off (powercfg /h off): with Fast Startup a shutdown
#     leaves a hibernated kernel made for the other machine's hardware.
# The host's display driver files (for -gpu partition) are not copied
# here: vslop delivers them into %ProgramData%\VirtualSlop\staged and the
# VSlopScreen service applies them (install.ps1's screen component).
# Exit status: 0 ready, 1 not elevated, 2 BitLocker is on (nothing changed).
$ErrorActionPreference = 'Continue'
function Say($m) { Write-Host "vslop-tools: hcs-prep: $m" }

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) { Say 'run this as Administrator'; exit 1 }

# 1. BitLocker
$bde = (& manage-bde.exe -status C: 2>&1) -join "`n"
if ($bde -match 'Protection Status:\s+Protection On') {
    Say 'STOP: BitLocker protection is on for C:. Turn it off (manage-bde -off C:), wait until C: is fully decrypted, then run this again.'
    exit 2
}
Say 'BitLocker: protection is off for C:'

# 2. boot drivers for Hyper-V's synthetic SCSI
foreach ($svc in 'vmbus', 'storvsc') {
    $k = "HKLM:\SYSTEM\CurrentControlSet\Services\$svc"
    if (-not (Test-Path $k)) { Say "WARNING: the $svc service is missing: this Windows cannot boot from Hyper-V's SCSI"; continue }
    $start = (Get-ItemProperty $k).Start
    if ($start -ne 0) { Set-ItemProperty $k -Name Start -Value 0 -Type DWord; Say "$svc made a boot driver (Start was $start)" }
    else { Say "$svc is a boot driver" }
    if (Test-Path "$k\StartOverride") { Remove-Item "$k\StartOverride" -Recurse -Force; Say "$svc StartOverride removed" }
}

# 3. hibernation / Fast Startup
& powercfg.exe /h off
if ($LASTEXITCODE -eq 0) { Say 'hibernation and Fast Startup off' } else { Say "powercfg /h off failed ($LASTEXITCODE)" }

Say 'done: shut Windows down (Start > Power > Shut down), then start the VM with -engine hcs'
exit 0
