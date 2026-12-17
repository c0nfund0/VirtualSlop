# SPDX-License-Identifier: GPL-2.0-or-later
# Optional: Windows' serial console (EMS/SAC) on COM1, for vslop's
# -serial tcp:PORT. After a restart Windows prints "SAC started and
# initialized" on the serial line, answers at a SAC> prompt there, and
# takes "shutdown" / "restart" from it - what test scripts wait for instead
# of guessing with timers. Run as Administrator. Turning it off again:
#   bcdedit /bootems '{bootmgr}' off; bcdedit /ems '{current}' off; bcdedit /bootems '{current}' off
# The SAC feature is downloaded from Windows Update (it can take several
# minutes and needs the network).
$ErrorActionPreference = 'Stop'
function Say($m) { Write-Host "vslop-tools: $m" }
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) { Say 'run this as Administrator'; exit 1 }
foreach ($a in @(@('/emssettings', 'EMSPORT:1', 'EMSBAUDRATE:115200'),
                 @('/set', '{bootmgr}', 'bootems', 'yes'),
                 @('/ems', '{current}', 'on'),
                 @('/bootems', '{current}', 'on'))) {
    & bcdedit.exe @a | Out-Host
    if ($LASTEXITCODE) { Say "bcdedit $($a -join ' ') failed"; exit 1 }
}
$cap = Get-WindowsCapability -Online -Name 'Windows.Desktop.EMS-SAC.Tools*' | Select-Object -First 1
if (-not $cap) { Say 'this Windows edition has no EMS-SAC feature'; exit 1 }
if ($cap.State -ne 'Installed') {
    Say "installing $($cap.Name) from Windows Update (slow)"
    Add-WindowsCapability -Online -Name $cap.Name | Out-Host
}
Say 'done: restart Windows; COM1 then carries the SAC console (115200 8N1).'
