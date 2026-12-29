# SPDX-License-Identifier: GPL-3.0-or-later
# gpup-logon.ps1 - the logon task gpup-win-prep.ps1 registers (elevated, in
# the user's desktop session). In the HCS VM of gpup_hcs_probe's windows
# mode (docs/GPUP_PLAN.md, option C step 5) it puts the proof on screen and
# sends it to the host; anywhere else (under vslop) the host's HvSocket
# service does not answer and it exits.
#
#  - first, new files from the host replace C:\vslop-gpup's (hvshot fetch)
#  - screenshots every 3 s (hvshot shots), with the logs' new lines
#  - run 12: the Virtual Display Driver (VirtualDrivers, MIT; GPUP_PLAN 5.18)
#    as a second monitor rendered on the NVIDIA adapter; Hyper-V Video stays
#  - run 13 (5.19): vslop-screen.exe installed as the service VSlopScreen
#    (auto start, LocalSystem): it streams whatever desktop has the input,
#    logon/lock/UAC included, to the host's one window, and owns the virtual
#    monitor: on and primary only while the stream runs and the host has not
#    chosen RDP (run 14), off otherwise, so RDP shows the live desktop
#  - .zip files from the host onto the desktop; gpu-watch.ps1 reports the
#    GPU engine use per process and adapter every 10 s
#  - d3dspin windowed for 20 s on the primary display (no cube left running)
#  - Device Manager; reports as text items: Display devices, pnputil,
#    nvidia-smi, dxdiag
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
        # run 17: the service's own files are never replaced during a live
        # session (run 16: a service restart here froze the picture). New
        # ones go to staged\; the service takes them at its next start
        # (it also fetches them itself then, before the virtual monitor is
        # on). Only before the service exists are they copied directly.
        $svc = Get-Service VSlopScreen -ErrorAction SilentlyContinue
        $stg = Join-Path $d 'staged'
        Remove-Item "$d\fetched.txt" -ErrorAction SilentlyContinue
        foreach ($f in 'vslop-screen.exe', 'vslop-vdd.exe') {
            $a = Get-FileHash (Join-Path $inc $f) -ErrorAction SilentlyContinue
            $b = Get-FileHash (Join-Path $d $f) -ErrorAction SilentlyContinue
            if ($a -and $svc -and $b -and $a.Hash -ne $b.Hash) {
                New-Item -ItemType Directory -Force $stg | Out-Null
                Move-Item -Force (Join-Path $inc $f) $stg
                "staged $f for the service's next start" | Out-File -Append -Encoding ascii "$d\fetched.txt"
            } elseif ($a -and $svc) {
                Remove-Item (Join-Path $inc $f) -ErrorAction SilentlyContinue
            }
        }
        Copy-Item -Force (Join-Path $inc '*') $d
        $got | Out-File -Append -Encoding ascii "$d\fetched.txt"
        & $hv text "$d\fetched.txt"
        $new = Get-FileHash (Join-Path $d 'gpup-logon.ps1') -ErrorAction SilentlyContinue
        if ($new -and $old -and $new.Hash -ne $old.Hash) {
            Start-Process powershell.exe -WindowStyle Hidden -ArgumentList '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "$d\gpup-logon.ps1", '-Updated'
            exit 0
        }
    }
}

Start-Process $hv -ArgumentList 'shots', '3', '0', '-watch', "$d\d3dspin.log", '-watch', "$d\vslop-screen.log", '-watch', "$d\vslop-service.log" -WindowStyle Hidden
$r = Join-Path $d 'reports'
New-Item -ItemType Directory -Force $r | Out-Null

# run 19: Secure Boot (the Microsoft Windows template), BitLocker and the
# TPM (none in the HCS VM yet), and whether the signed drivers loaded
$sb = @("== $(Get-Date -Format 'HH:mm:ss') Secure Boot")
try { $sb += "Confirm-SecureBootUEFI: $(Confirm-SecureBootUEFI)" } catch { $sb += "Confirm-SecureBootUEFI: $($_.Exception.Message)" }
try { $sb += (Get-BitLockerVolume -MountPoint C: | Format-List MountPoint, VolumeStatus, ProtectionStatus, KeyProtector | Out-String) } catch { $sb += "BitLocker: $($_.Exception.Message)" }
try { $sb += (Get-Tpm | Format-List TpmPresent, TpmReady | Out-String) } catch { $sb += "TPM: $($_.Exception.Message)" }
$sb += (Get-PnpDevice -Class Display -ErrorAction SilentlyContinue | Format-Table -AutoSize Status, Problem, FriendlyName | Out-String)
$sb | Out-File -Encoding ascii (Join-Path $r 'secureboot.txt')
& $hv text (Join-Path $r 'secureboot.txt')

# run 12: the virtual monitor on the NVIDIA adapter. Settings first (the
# driver reads them when it starts), then its publisher certificate into the
# machine's TrustedPublisher (as the project's silent-install.ps1 does; the
# chain is GlobalSign's), then the root device and driver (vslop-vdd.exe,
# like nefcon/devcon "install MttVDD.inf Root\MttVDD"). Test signing is
# never turned on here: a refusal is logged for the owner.
$vlog = Join-Path $r 'vdd.txt'
$vl = @("== $(Get-Date -Format 'HH:mm:ss') virtual display")
$vdir = Join-Path $d 'vdd'
New-Item -ItemType Directory -Force $vdir | Out-Null
foreach ($f in 'MttVDD.inf', 'MttVDD.cat', 'MttVDD.dll', 'LICENSE-VirtualDisplayDriver.txt') {
    if (Test-Path (Join-Path $d $f)) { Copy-Item -Force (Join-Path $d $f) $vdir }
}
$nv = (Get-CimInstance Win32_VideoController | Where-Object { $_.Name -match 'NVIDIA' } | Select-Object -First 1).Name
if (-not $nv) { $nv = 'default' }
$vl += "render GPU for the virtual monitor: $nv"
$tmpl = Join-Path $d 'vdd_settings.xml'
if ((Test-Path (Join-Path $vdir 'MttVDD.inf')) -and (Test-Path $tmpl)) {
    $x = Get-Content -Raw $tmpl
    $x = $x -replace '<count>\d+</count>', '<count>1</count>'
    $x = $x -replace '<friendlyname>[^<]*</friendlyname>', "<friendlyname>$([Security.SecurityElement]::Escape($nv))</friendlyname>"
    $rates = (60, 120, 144, 160, 165 | ForEach-Object { "        <g_refresh_rate>$_</g_refresh_rate>" }) -join "`r`n"
    $x = $x -replace '(?s)(<global>).*?(</global>)', "`$1`r`n$rates`r`n    `$2"
    $res = ((1920, 1080), (1600, 900) | ForEach-Object { "        <resolution>`r`n            <width>$($_[0])</width>`r`n            <height>$($_[1])</height>`r`n            <refresh_rate>144</refresh_rate>`r`n        </resolution>" }) -join "`r`n"
    $x = $x -replace '(?s)(<resolutions>).*?(</resolutions>)', "`$1`r`n$res`r`n    `$2"
    New-Item -ItemType Directory -Force 'C:\VirtualDisplayDriver' | Out-Null
    [IO.File]::WriteAllText('C:\VirtualDisplayDriver\vdd_settings.xml', $x, (New-Object Text.UTF8Encoding $false))
    $vl += 'wrote C:\VirtualDisplayDriver\vdd_settings.xml (1 monitor, 1920x1080 and 1600x900, 60/120/144/160/165 Hz)'
    # run 21: DWM multiplane overlays off as a test (mpo.txt "off", from the
    # host's put folder): OverlayTestMode=5, effective from the next boot;
    # "on" (the default) removes the value again if this script set it
    $mpo = (Get-Content (Join-Path $d 'mpo.txt') -ErrorAction SilentlyContinue | Select-Object -First 1)
    $dwm = 'HKLM:\SOFTWARE\Microsoft\Windows\Dwm'
    $mark = Join-Path $d 'mpo-set-by-vslop'
    if ($mpo -match 'off') {
        Set-ItemProperty $dwm -Name OverlayTestMode -Type DWord -Value 5
        New-Item -ItemType File -Force $mark | Out-Null
        $vl += 'DWM overlays: OverlayTestMode=5 (off; takes effect from the next boot)'
    } elseif (Test-Path $mark) {
        Remove-ItemProperty $dwm -Name OverlayTestMode -ErrorAction SilentlyContinue
        Remove-Item $mark
        $vl += 'DWM overlays: OverlayTestMode removed (on again from the next boot)'
    }
    $vl += "DWM OverlayTestMode now: $((Get-ItemProperty $dwm -ErrorAction SilentlyContinue).OverlayTestMode)"
    if ($x -match '<HardwareCursor>([^<]*)</HardwareCursor>') { $vl += "HardwareCursor: $($Matches[1]) (read by the driver when it starts)" }
    try {
        $cs = New-Object Security.Cryptography.X509Certificates.X509Certificate2Collection
        $cs.Import([IO.File]::ReadAllBytes((Join-Path $vdir 'MttVDD.cat')))
        $store = New-Object Security.Cryptography.X509Certificates.X509Store 'TrustedPublisher', 'LocalMachine'
        $store.Open('ReadWrite')
        foreach ($c in $cs) {
            $ca = $c.Extensions | Where-Object { $_ -is [Security.Cryptography.X509Certificates.X509BasicConstraintsExtension] -and $_.CertificateAuthority }
            if (-not $ca) { $store.Add($c); $vl += "TrustedPublisher: $($c.Subject) ($($c.Thumbprint))" }
        }
        $store.Close()
    } catch { $vl += "certificate import failed: $_" }
    $vdd = Join-Path $d 'vslop-vdd.exe'
    $st = & $vdd status 2>&1
    if (($st -join "`n") -match ': running|\(disabled\)') {  # run 17: disabled = the service turned it off
        $vl += 'already installed and running:'
        $vl += $st
    } else {
        $vl += (& $vdd install (Join-Path $vdir 'MttVDD.inf') 2>&1)
        $vl += "exit code $LASTEXITCODE"
        Start-Sleep -Seconds 5
    }
    $vl += (& $vdd modes 2>&1)
} else {
    $vl += 'no MttVDD.inf / vdd_settings.xml from the host: skipped'
}
# run 13: the service (installed or updated, then started): it enables the
# virtual monitor, makes it primary and starts the capture in the console
# session; the old per-logon start of vslop-screen is gone. Run 17: -install
# leaves a running service with the same exe alone.
$vs = Join-Path $d 'vslop-screen.exe'
if (Test-Path $vs) {
    $p = Start-Process $vs -ArgumentList '-install' -Wait -PassThru -WindowStyle Hidden -RedirectStandardOutput "$r\service-install.txt"
    $vl += (Get-Content "$r\service-install.txt" -ErrorAction SilentlyContinue)
    $vl += "vslop-screen -install: exit code $($p.ExitCode)"
    Start-Sleep -Seconds 8
    $vl += (Get-Service VSlopScreen -ErrorAction SilentlyContinue | Format-List Name, Status, StartType | Out-String)
    $vl += (& (Join-Path $d 'vslop-vdd.exe') status 2>&1)
}
$vl | Out-File -Encoding ascii $vlog
& $hv text $vlog

# files for the owner to try (any .zip from the host): onto the desktop
Get-ChildItem $d -Filter *.zip -File -ErrorAction SilentlyContinue | ForEach-Object { Copy-Item -Force $_.FullName ([Environment]::GetFolderPath('Desktop')) }
# run 11: games on the NVIDIA adapter, and a report of which adapter each
# process uses. Per-app GPU preference "high performance" for every .exe
# under the desktop's Fairwind folders (Settings > Display > Graphics does
# the same), then every 10 s the GPU engine use per process and adapter.
$desk = [Environment]::GetFolderPath('Desktop')
$pref = 'HKCU:\Software\Microsoft\DirectX\UserGpuPreferences'
New-Item -Force $pref | Out-Null
Get-ChildItem $desk -Directory -Filter 'Fairwind*' -ErrorAction SilentlyContinue |
    Get-ChildItem -Recurse -Filter *.exe -ErrorAction SilentlyContinue |
    ForEach-Object { Remove-ItemProperty $pref -Name $_.FullName -ErrorAction SilentlyContinue }  # run 11b: 'high performance' gave a DirectX error, back to the default
$gpurep = Join-Path $d 'reports\gpu-use.txt'
Start-Process powershell.exe -WindowStyle Hidden -ArgumentList '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "$d\gpu-watch.ps1", $gpurep, $hv
$lines0 = @()
Get-CimInstance Win32_VideoController | ForEach-Object { $lines0 += "$($_.Name)  $($_.Status)" }
$lines0 += "adapter LUIDs (dxdiag / d3dspin -list):"
$lines0 += (& (Join-Path $d 'd3dspin.exe') -list 2>&1)
$lines0 | Out-File -Encoding ascii (Join-Path $d 'reports\adapters.txt')
& $hv text (Join-Path $d 'reports\adapters.txt')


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

Remove-Item "$d\d3dspin.log" -ErrorAction SilentlyContinue
# run 12: d3dspin in a window for 20 s on the primary display (the virtual
# monitor): its default adapter and whether a flip-model swap chain works
# there; then it ends, so the game has the GPU to itself
$spin = Start-Process (Join-Path $d 'd3dspin.exe') -ArgumentList '-seconds', '20' -WorkingDirectory $d -PassThru -RedirectStandardOutput "$r\d3dspin-vdd.txt" -RedirectStandardError "$r\d3dspin-vdd-err.txt"
Start-Sleep -Seconds 3
Place $spin $half 0 $half $sh
$spin.WaitForExit(40000) | Out-Null
& $hv text "$r\d3dspin-vdd.txt"
& $hv text "$r\d3dspin-vdd-err.txt"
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
