# SPDX-License-Identifier: GPL-3.0-or-later
# gpup-logon.ps1 - the logon task gpup-win-prep.ps1 registers (elevated, in
# the user's desktop session). In the HCS VM of gpup_hcs_probe's windows
# mode (docs/GPUP_PLAN.md, option C step 5) it puts the proof on screen and
# sends it to the host; anywhere else (under vslop) the host's HvSocket
# service does not answer and it exits.
#
#  - screenshots every 3 s (hvshot shots), with d3dspin.log's new lines
#  - Device Manager on the left half, d3dspin (D3D11 spinning cube, fps
#    and adapter in its title) on the right half
#  - reports as text items: Display devices, pnputil, nvidia-smi, dxdiag
#  - vslop-screen.exe: the fast display stream to the host (if present)
#  - first, new files from the host replace C:\vslop-gpup's (hvshot fetch)
#  - before the window: d3dspin -headless for 20 s, plain, -quiet -nocheck and -heavy 5
#    (reports\headless*.txt), to compare with the host and to log stalls
param([switch]$Updated)
$d = 'C:\vslop-gpup'
$hv = Join-Path $d 'hvshot.exe'
& $hv probe 120
if ($LASTEXITCODE -ne 0) { exit 0 }  # not in the HCS VM

# Hands-off updates: the files the host serves (gpup_hcs_probe --in DIR)
# replace those in C:\vslop-gpup before anything starts. A new copy of
# this script is started in its place (once: -Updated).
if (-not $Updated) {
    $inc = Join-Path $d 'incoming'
    Remove-Item $inc -Recurse -Force -ErrorAction SilentlyContinue
    $got = & $hv fetch $inc
    if ($LASTEXITCODE -eq 0) {
        $old = Get-FileHash (Join-Path $d 'gpup-logon.ps1') -ErrorAction SilentlyContinue
        Copy-Item -Force (Join-Path $inc '*') $d
        $got | Out-File -Encoding ascii "$d\fetched.txt"
        & $hv text "$d\fetched.txt"
        $new = Get-FileHash (Join-Path $d 'gpup-logon.ps1') -ErrorAction SilentlyContinue
        if ($new -and $old -and $new.Hash -ne $old.Hash) {
            Start-Process powershell.exe -WindowStyle Hidden -ArgumentList '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "$d\gpup-logon.ps1", '-Updated'
            exit 0
        }
    }
}

Start-Process $hv -ArgumentList 'shots', '3', '0', '-watch', "$d\d3dspin.log", '-watch', "$d\vslop-screen.log" -WindowStyle Hidden

Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class W {
    [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr a, int x, int y, int cx, int cy, uint f);
    [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
    [DllImport("user32.dll")] public static extern int GetSystemMetrics(int i);
}
'@
function Place($proc, $x, $y, $w, $h) {
    for ($i = 0; $i -lt 30; $i++) {
        $proc.Refresh()
        if ($proc.MainWindowHandle -ne [IntPtr]::Zero) {
            [W]::ShowWindow($proc.MainWindowHandle, 1) | Out-Null
            [W]::SetWindowPos($proc.MainWindowHandle, [IntPtr]::Zero, $x, $y, $w, $h, 0x40) | Out-Null
            return
        }
        Start-Sleep -Milliseconds 500
    }
}
$sw = [W]::GetSystemMetrics(0); $sh = [W]::GetSystemMetrics(1) - 48
$half = [int]($sw / 2)

$mmc = Start-Process mmc.exe -ArgumentList 'devmgmt.msc' -PassThru
Start-Sleep -Seconds 3
$mmcw = Get-Process mmc -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowHandle -ne [IntPtr]::Zero } | Select-Object -First 1
if ($mmcw) { Place $mmcw 0 0 $half $sh }

# GPU-only measurement first (no window), to compare with the host
New-Item -ItemType Directory -Force (Join-Path $d 'reports') | Out-Null
Start-Process (Join-Path $d 'd3dspin.exe') -ArgumentList '-headless', '-seconds', '20' -WorkingDirectory $d -Wait -WindowStyle Hidden -RedirectStandardOutput "$d\reports\headless.txt" -RedirectStandardError "$d\reports\headless-err.txt"
& $hv text "$d\reports\headless.txt"
& $hv text "$d\reports\headless-err.txt"
# nothing once a second: no pixel read-back, no per-second output (run 5:
# the ~100 ms stalls come on whole seconds also with -nocheck)
Start-Process (Join-Path $d 'd3dspin.exe') -ArgumentList '-headless', '-quiet', '-nocheck', '-seconds', '20' -WorkingDirectory $d -Wait -WindowStyle Hidden -RedirectStandardOutput "$d\reports\headless-quiet.txt" -RedirectStandardError "$d\reports\headless-quiet-err.txt"
& $hv text "$d\reports\headless-quiet.txt"
& $hv text "$d\reports\headless-quiet-err.txt"
# the same with the GPU's time dominating (-heavy 5: 5000 extra cubes a
# frame); slow-frame lines show whether the stalls are periodic
Start-Process (Join-Path $d 'd3dspin.exe') -ArgumentList '-headless', '-heavy', '5', '-seconds', '20' -WorkingDirectory $d -Wait -WindowStyle Hidden -RedirectStandardOutput "$d\reports\headless-heavy.txt" -RedirectStandardError "$d\reports\headless-heavy-err.txt"
& $hv text "$d\reports\headless-heavy.txt"
& $hv text "$d\reports\headless-heavy-err.txt"
Remove-Item "$d\d3dspin.log" -ErrorAction SilentlyContinue
$spin = Start-Process (Join-Path $d 'd3dspin.exe') -WorkingDirectory $d -PassThru
Place $spin $half 0 ($sw - $half) $sh

# the fast display stream to the host (step 5c): raw changed rectangles over
# the HvSocket to gpup_hcs_fastview, input back with SendInput
$vs = Join-Path $d 'vslop-screen.exe'
if (Test-Path $vs) { Start-Process $vs -WorkingDirectory $d }

$r = Join-Path $d 'reports'
New-Item -ItemType Directory -Force $r | Out-Null
Get-PnpDevice -Class Display | Format-List Status, Problem, FriendlyName, InstanceId, Manufacturer |
    Out-File -Encoding ascii "$r\display-devices.txt"
& $hv text "$r\display-devices.txt"
pnputil /enum-devices /class Display /drivers | Out-File -Encoding ascii "$r\pnputil-display.txt"
& $hv text "$r\pnputil-display.txt"
$smi = Get-ChildItem 'C:\Windows\System32\HostDriverStore\FileRepository\*\nvidia-smi.exe' -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $smi) { $smi = Get-Item 'C:\Windows\System32\nvidia-smi.exe' -ErrorAction SilentlyContinue }
if ($smi) { & $smi.FullName 2>&1 | Out-File -Encoding ascii "$r\nvidia-smi.txt" } else { 'nvidia-smi.exe not found' | Out-File -Encoding ascii "$r\nvidia-smi.txt" }
& $hv text "$r\nvidia-smi.txt"
Start-Process dxdiag.exe -ArgumentList '/t', "$r\dxdiag.txt" -Wait
& $hv text "$r\dxdiag.txt"
