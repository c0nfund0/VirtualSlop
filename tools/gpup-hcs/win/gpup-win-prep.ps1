# SPDX-License-Identifier: GPL-3.0-or-later
# gpup-win-prep.ps1 - runs ELEVATED inside the Windows 11 test VM (under
# vslop), started by gpup-win-prep.cmd from C:\vslop-gpup. Prepares the
# guest for booting as an HCS VM with Hyper-V's GPU-P (docs/GPUP_PLAN.md,
# option C step 5). Writes C:\vslop-gpup\prep-report.txt.
#
#  1. BitLocker: reports manage-bde -status C:. With protection on, it
#     stops: the HCS VM has another TPM, so the disk would ask for the
#     recovery key.
#  2. Boot from Hyper-V's SCSI: vmbus and storvsc must be boot-start
#     (Start = 0); sets them if not and removes StartOverride.
#  3. Hibernation off (powercfg /h off): with Fast Startup on, a shutdown
#     under vslop leaves a hibernated kernel for other hardware.
#  4. EMS/SAC on COM1 (bcdedit), so the host can type into SAC.
#  5. The host's NVIDIA driver package (hostdrv\, put in the share by
#     hcs-w0.cmd on the host) into C:\Windows\System32\HostDriverStore\
#     FileRepository\<package>, and its nv* files for System32/SysWOW64.
#  6. A logon task "vslop-gpup-logon" (the current user, highest
#     privileges) running gpup-logon.ps1, which does nothing unless the
#     host's HvSocket service answers (so it is idle under vslop).
# -Remove deletes the logon task only.
param([switch]$Remove)
$ErrorActionPreference = 'Continue'
$d = 'C:\vslop-gpup'
$report = Join-Path $d 'prep-report.txt'
Start-Transcript -Path $report -Force | Out-Null
function Say($t) { Write-Output "prep: $t" }

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) { Say 'NOT elevated: nothing done (run gpup-win-prep.cmd)'; Stop-Transcript | Out-Null; exit 1 }

if ($Remove) {
    Unregister-ScheduledTask -TaskName 'vslop-gpup-logon' -Confirm:$false -ErrorAction SilentlyContinue
    Say 'logon task removed'
    Stop-Transcript | Out-Null; exit 0
}

Say "computer $env:COMPUTERNAME, $((Get-CimInstance Win32_OperatingSystem).Caption) $((Get-CimInstance Win32_OperatingSystem).BuildNumber)"

# 1. BitLocker
$bde = (manage-bde -status C: 2>&1) -join "`n"
Say "manage-bde -status C:`n$bde"
if ($bde -match 'Protection Status:\s+Protection On') {
    Say 'STOP: BitLocker protection is ON for C:. Turn it off (manage-bde -off C:) and wait for decryption before converting the disk.'
    Stop-Transcript | Out-Null; exit 2
}

# 2. boot drivers for Hyper-V's synthetic SCSI
foreach ($svc in 'vmbus', 'storvsc') {
    $k = "HKLM:\SYSTEM\CurrentControlSet\Services\$svc"
    if (-not (Test-Path $k)) { Say "WARNING: service $svc missing"; continue }
    $start = (Get-ItemProperty $k).Start
    Say "$svc Start = $start"
    if ($start -ne 0) { Set-ItemProperty $k -Name Start -Value 0 -Type DWord; Say "$svc Start set to 0" }
    if (Test-Path "$k\StartOverride") { Remove-Item "$k\StartOverride" -Recurse -Force; Say "$svc StartOverride removed" }
}

# 3. hibernation / Fast Startup
powercfg /h off
Say "hibernation off (exit $LASTEXITCODE)"

# 4. EMS / SAC on COM1
$cur = (bcdedit /enum '{current}' 2>&1) -join "`n"
if ($cur -notmatch '(?m)^ems\s+Yes') {
    bcdedit /ems '{current}' on | Out-Null
    bcdedit /emssettings EMSPORT:1 EMSBAUDRATE:115200 | Out-Null
    Say 'EMS turned on for the current boot entry (COM1, 115200)'
} else { Say 'EMS already on' }
Say "bcdedit /enum {current}:`n$((bcdedit /enum '{current}' 2>&1) -join "`n")"

# 5. the host's NVIDIA driver package
$hd = Join-Path $d 'hostdrv'
$fr = 'C:\Windows\System32\HostDriverStore\FileRepository'
if (Test-Path (Join-Path $hd 'FileRepository')) {
    New-Item -ItemType Directory -Force $fr | Out-Null
    foreach ($pkg in Get-ChildItem (Join-Path $hd 'FileRepository') -Directory) {
        robocopy $pkg.FullName (Join-Path $fr $pkg.Name) /E /R:1 /W:1 /NFL /NDL /NJH /NJS /NP | Out-Null
        Say "HostDriverStore: $($pkg.Name) copied (robocopy exit $LASTEXITCODE)"
    }
    foreach ($sub in 'System32', 'SysWOW64') {
        $src = Join-Path $hd $sub
        if (Test-Path $src) {
            robocopy $src "C:\Windows\$sub" /R:1 /W:1 /NFL /NDL /NJH /NJS /NP | Out-Null
            Say "$sub files copied (robocopy exit $LASTEXITCODE): $((Get-ChildItem $src -File).Name -join ', ')"
        }
    }
    Remove-Item $hd -Recurse -Force
} else {
    Say "no $hd (hcs-w0.cmd puts it in the share); HostDriverStore left as it is"
}
Say "HostDriverStore packages now: $((Get-ChildItem $fr -Directory -ErrorAction SilentlyContinue).Name -join ', ')"

# 6. the logon task
icacls $d /grant '*S-1-5-32-545:(OI)(CI)M' | Out-Null
$user = "$env:USERDOMAIN\$env:USERNAME"
$act = New-ScheduledTaskAction -Execute 'powershell.exe' -Argument "-NoProfile -WindowStyle Hidden -ExecutionPolicy Bypass -File $d\gpup-logon.ps1"
$trg = New-ScheduledTaskTrigger -AtLogOn -User $user
$pri = New-ScheduledTaskPrincipal -UserId $user -LogonType Interactive -RunLevel Highest
$set = New-ScheduledTaskSettingsSet -ExecutionTimeLimit ([TimeSpan]::Zero) -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries
Register-ScheduledTask -TaskName 'vslop-gpup-logon' -Action $act -Trigger $trg -Principal $pri -Settings $set -Force | Out-Null
Say "logon task vslop-gpup-logon for $user registered"

foreach ($f in 'hvshot.exe', 'd3dspin.exe', 'gpup-logon.ps1') {
    Say "$f present: $(Test-Path (Join-Path $d $f))"
}
Say "display devices now:`n$((Get-PnpDevice -Class Display -ErrorAction SilentlyContinue | Format-Table -AutoSize Status, FriendlyName, InstanceId | Out-String).Trim())"
Say 'done: shut the VM down normally (Start > Power > Shut down) before the disk is converted'
Stop-Transcript | Out-Null
