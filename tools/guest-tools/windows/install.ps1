# SPDX-License-Identifier: GPL-3.0-or-later
# vslop guest tools for Windows 10/11 (x64): drivers for vslop's virtio
# devices, WinFsp and the shared-folder service. Run install.cmd as
# Administrator (it starts this script). Safe to run again: what is already
# installed is left as it is or updated in place.
#
# Nothing is installed unless its signature checks out first: driver
# catalogs must carry a valid signature from Microsoft's hardware signing
# (WHQL or attestation), the WinFsp installer one from its publisher.
# Files that are run (the WinFsp installer, virtiofs.exe) are copied into
# a folder only Administrators can write first and checked there: checked
# where they lie, a copy of the disc in a folder other users can write to
# could be swapped between the check and its use. Driver packages are
# checked again by Windows itself (pnputil) against their catalog.
#
# The guest agent (vslop -agent: clipboard and files) is vslop's own
# program and carries no signature; it is copied into Program Files (only
# Administrators can replace it there) and started at every user's logon
# from HKLM\...\Run, as that user, never elevated. After installing it is
# started at once in the desktop user's session (a one-off scheduled task
# as that user, Limited), and its log tells whether it reached vslop; a VM
# started without -agent (no virtio-serial device, 1AF4:1043) is named as
# the reason.
param([switch]$NoFs, [switch]$NoGpu, [switch]$NoNet, [switch]$NoAgent, [switch]$NoInput, [switch]$NoDisk)
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path

function Say($m) { Write-Host "vslop-tools: $m" }

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) { Say 'run this as Administrator (right-click install.cmd, Run as administrator)'; exit 1 }
if (-not [Environment]::Is64BitOperatingSystem) { Say 'only 64-bit Windows is supported'; exit 1 }

$build = [Environment]::OSVersion.Version.Build
$os = if ($build -ge 22000) { 'w11' } else { 'w10' }
Say "Windows build ${build}: using the $os drivers"

# Valid Authenticode signature (embedded, or through a catalog Windows
# already trusts) whose signer's subject matches one of $subjectLike.
function Test-Signed($file, [string[]]$subjectLike) {
    $s = Get-AuthenticodeSignature -FilePath $file
    if ($s.Status -ne 'Valid') { Say "REFUSED: $file is not validly signed ($($s.Status))"; return $false }
    $subj = $s.SignerCertificate.Subject
    foreach ($p in $subjectLike) { if ($subj -like $p) { return $true } }
    Say "REFUSED: $file is signed by '$subj', expected $($subjectLike -join ' or ')"
    return $false
}

$msHw = '*Microsoft Windows Hardware Compatibility Publisher*'
$failed = 0
$needRestart = $false
$portRestart = $false
$safe = Join-Path $env:ProgramFiles 'vslop-tools'   # Program Files: Administrators-only writes
New-Item -ItemType Directory -Force -Path $safe | Out-Null

function Install-Driver($name) {
    $dir = Join-Path $here "drivers\$name\$os\amd64"
    $inf = Get-ChildItem -Path $dir -Filter *.inf | Select-Object -First 1
    $cat = Get-ChildItem -Path $dir -Filter *.cat | Select-Object -First 1
    if (-not $inf -or -not $cat) { Say "no driver package in $dir"; $script:failed++; return }
    if (-not (Test-Signed $cat.FullName $msHw)) { $script:failed++; return }
    Say "installing driver $name"
    & pnputil.exe /add-driver $inf.FullName /install | Out-Host
    # 0 = done, 259 = nothing new to install (already there / no such device yet), 3010 = reboot needed
    if ($LASTEXITCODE -notin 0, 259, 3010) { Say "pnputil failed for $name ($LASTEXITCODE)"; $script:failed++ }
}

if (-not $NoFs) {
    # Shared folders (vslop -share): viofs driver, WinFsp, the VirtioFsSvc service
    Install-Driver 'viofs'
    $msi = Get-ChildItem -Path (Join-Path $here 'winfsp') -Filter 'winfsp-*.msi' | Select-Object -First 1
    $have = Get-ItemProperty -Path 'HKLM:\SOFTWARE\WOW6432Node\WinFsp' -ErrorAction SilentlyContinue
    if ($have) { Say "WinFsp already installed ($($have.InstallDir))" }
    elseif (-not $msi) { Say 'no WinFsp installer on the disc'; $failed++ }
    else {
        $msiCopy = Join-Path $safe $msi.Name
        Copy-Item -Force $msi.FullName $msiCopy
        if (Test-Signed $msiCopy '*Navimatics*') {
            Say "installing $($msi.Name)"
            $p = Start-Process msiexec.exe -ArgumentList @('/i', "`"$msiCopy`"", '/qn', '/norestart') -Wait -PassThru
            if ($p.ExitCode -notin 0, 3010) { Say "WinFsp install failed ($($p.ExitCode))"; $failed++ }
        } else { $failed++ }
        Remove-Item -Force $msiCopy -ErrorAction SilentlyContinue
    }

    # The service runs virtiofs.exe; copy it off the disc so it survives ejecting it
    $src = Join-Path $here "drivers\viofs\$os\amd64\virtiofs.exe"
    $dst = Join-Path $safe 'viofs'
    if (Test-Path $src) {
        New-Item -ItemType Directory -Force -Path $dst | Out-Null
        $new = Join-Path $dst 'virtiofs.new.exe'
        Copy-Item -Force $src $new
        if (-not (Test-Signed $new @($msHw, '*Red Hat*'))) {
            Remove-Item -Force $new -ErrorAction SilentlyContinue
            $failed++
        }
        else {
            $svc = Get-Service -Name VirtioFsSvc -ErrorAction SilentlyContinue
            if ($svc -and $svc.Status -eq 'Running') { Stop-Service VirtioFsSvc -Force }
            $exe = Join-Path $dst 'virtiofs.exe'
            (Get-Item $new).Attributes = 'Normal'      # files copied off a CD are read-only
            if (Test-Path $exe) { Remove-Item -Force $exe }
            Move-Item $new $exe
            if (-not $svc) {
                Say 'creating the VirtioFsSvc service'
                & sc.exe create VirtioFsSvc binPath= "`"$exe`"" start= auto depend= 'WinFsp.Launcher/VirtioFsDrv' DisplayName= 'Virtio FS Service' | Out-Host
            } else {
                & sc.exe config VirtioFsSvc start= auto | Out-Null
            }
            Start-Service VirtioFsSvc -ErrorAction SilentlyContinue
            $svc = Get-Service -Name VirtioFsSvc -ErrorAction SilentlyContinue
            if ($svc -and $svc.Status -eq 'Running') { Say 'VirtioFsSvc running: shared folders appear as drive letters' }
            else { Say 'VirtioFsSvc installed; it starts when vslop runs with -share (and after a restart)' }
        }
    }
}

if (-not $NoGpu) {
    # virtio-gpu display (vslop's virtio-gpu device; harmless without it)
    Install-Driver 'viogpudo'
}

if (-not $NoNet) {
    # virtio-net network card (vslop -net user,model=virtio; harmless without it)
    Install-Driver 'NetKVM'
}

if (-not $NoInput) {
    # virtio keyboard and tablet (vslop -virtio-input, -profile secure; harmless
    # without them): vioinput with its HID minidriver viohidkmdf
    Install-Driver 'vioinput'
}
# virtio-rng (vslop -rng, on by default since 0.4; harmless without it):
# viorng, so the device is not an unknown one in Device Manager; Windows'
# own random number generator can then take entropy from the host
Install-Driver 'viorng'
if (-not $NoDisk) {
    # virtio-blk disk driver (vslop -hd-bus virtio). Install it while Windows
    # still starts from its SATA/IDE disk: pnputil puts it in the driver
    # store, and with no virtio disk present yet the viostor service is then
    # made here as a boot driver - what Windows would make when it installs
    # the device (viostor.inf's scsi_Service_Inst). That alone is not
    # enough (WHP, Windows 11 23H2: INACCESSIBLE_BOOT_DEVICE): Windows must
    # also have installed viostor on a virtio-blk device once, which vslop's
    # -virtio-blk-empty gives it while the disk is still on SATA/IDE.
    Install-Driver 'viostor'
    $svc = 'HKLM:\SYSTEM\CurrentControlSet\Services\viostor'
    $vblk = @(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like 'PCI\VEN_1AF4&DEV_1042*' -and $_.Status -eq 'OK' })
    $next = if ($vblk) { 'ready for virtio-blk: shut Windows down, then start vslop with -hd-bus virtio' }
            else { 'shut Windows down, start vslop once more on SATA with -virtio-blk-empty added (Windows installs viostor on that disk), shut down again, then use -hd-bus virtio' }
    if (Test-Path $svc) {
        Set-ItemProperty -Path $svc -Name Start -Value 0 -Type DWord
        Say "viostor is a boot driver; $next"
    } else {
        $repo = Join-Path $env:SystemRoot 'System32\DriverStore\FileRepository'
        $sys = Get-ChildItem -Path $repo -Filter 'viostor.inf_amd64_*' -Directory -ErrorAction SilentlyContinue |
            Sort-Object LastWriteTime -Descending | ForEach-Object { Join-Path $_.FullName 'viostor.sys' } |
            Where-Object { Test-Path $_ } | Select-Object -First 1
        if (-not $sys) { Say 'viostor.sys is not in the driver store: the disk driver was not installed'; $failed++ }
        elseif (-not (Test-Signed $sys $msHw)) { $failed++ }
        else {
            $img = '\SystemRoot\' + $sys.Substring($env:SystemRoot.Length).TrimStart('\')
            New-Item -Path $svc -Force | Out-Null
            New-ItemProperty -Path $svc -Name Type -Value 1 -PropertyType DWord -Force | Out-Null
            New-ItemProperty -Path $svc -Name Start -Value 0 -PropertyType DWord -Force | Out-Null
            New-ItemProperty -Path $svc -Name ErrorControl -Value 1 -PropertyType DWord -Force | Out-Null
            New-ItemProperty -Path $svc -Name Group -Value 'SCSI miniport' -PropertyType String -Force | Out-Null
            New-ItemProperty -Path $svc -Name ImagePath -Value $img -PropertyType ExpandString -Force | Out-Null
            New-Item -Path "$svc\Parameters\PnpInterface" -Force | Out-Null
            New-ItemProperty -Path "$svc\Parameters\PnpInterface" -Name '5' -Value 1 -PropertyType DWord -Force | Out-Null
            New-ItemProperty -Path "$svc\Parameters" -Name BusType -Value 1 -PropertyType DWord -Force | Out-Null
            Say "viostor made a boot driver ($img); $next"
        }
    }
}

if (-not $NoAgent) {
    # Clipboard and file transfer with the host (vslop -agent, or -guest-tools):
    # the vioserial driver and vslop-agent.exe, started at logon
    Install-Driver 'vioserial'
    $src = Join-Path $here 'agent\vslop-agent.exe'
    $dst = Join-Path $safe 'agent'
    if (-not (Test-Path $src)) { Say 'no vslop-agent.exe on the disc'; $failed++ }
    else {
        New-Item -ItemType Directory -Force -Path $dst | Out-Null
        $exe = Join-Path $dst 'vslop-agent.exe'
        Get-Process -Name 'vslop-agent' -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
        Start-Sleep -Milliseconds 500
        Copy-Item -Force $src $exe
        (Get-Item $exe).Attributes = 'Normal'
        Set-ItemProperty -Path 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Run' -Name 'vslop-agent' -Value "`"$exe`""
        Say 'guest agent installed (starts at every logon)'

        # The agent port: vslop's virtio-serial device (1AF4:1043), there only
        # when vslop runs with -agent (or -guest-tools)
        $port = Get-CimInstance Win32_PnPEntity -ErrorAction SilentlyContinue |
            Where-Object { $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1043*' -or $_.PNPDeviceID -like 'PCI\VEN_1AF4&DEV_1003*' }
        # The user at the desktop: the agent runs as them, never elevated
        $user = (Get-CimInstance Win32_ComputerSystem -ErrorAction SilentlyContinue).UserName
        $log = $null
        if ($user) {
            try {
                $sid = (New-Object Security.Principal.NTAccount($user)).Translate([Security.Principal.SecurityIdentifier]).Value
                $prof = (Get-CimInstance Win32_UserProfile -ErrorAction SilentlyContinue | Where-Object { $_.SID -eq $sid }).LocalPath
                if ($prof) { $log = Join-Path $prof 'AppData\Local\vslop-agent.log' }
            } catch { }
        }
        $logStart = 0
        if ($log -and (Test-Path $log)) { $logStart = (Get-Item $log).Length }

        # vioserial gives its ports to SYSTEM and Administrators only
        # (SDDL_DEVOBJ_SYS_ALL_ADM_ALL), so the agent, running as the desktop
        # user and never elevated, got "access denied". Open the port device
        # to interactive users as well (the device's own security setting,
        # which Windows applies when the device starts). Not restarted here:
        # on WHP (Windows 11 23H2) a port restarted with pnputil connected and
        # then failed every read with error 995 until Windows restarted, so
        # a changed setting asks for a restart of Windows instead. Ports this
        # VM has not had yet (vslop started without -agent) get it when this
        # script runs again.
        $ports = @(Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like '*\VIOSERIALPORT\*' })
        if ($ports) {
            if (-not ('VslopDevSec' -as [type])) {
                Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class VslopDevSec {
    [StructLayout(LayoutKind.Sequential)]
    struct DevInfo { public int cbSize; public Guid ClassGuid; public int DevInst; public IntPtr Reserved; }
    [DllImport("setupapi.dll", SetLastError = true)]
    static extern IntPtr SetupDiCreateDeviceInfoList(IntPtr guid, IntPtr hwnd);
    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool SetupDiOpenDeviceInfoW(IntPtr set, string id, IntPtr hwnd, int flags, ref DevInfo d);
    [DllImport("setupapi.dll", SetLastError = true)]
    static extern bool SetupDiSetDeviceRegistryPropertyW(IntPtr set, ref DevInfo d, int prop, byte[] buf, int len);
    [DllImport("setupapi.dll")]
    static extern bool SetupDiDestroyDeviceInfoList(IntPtr set);
    // SPDRP_SECURITY_SDS (0x18): the device's security descriptor as SDDL; 0 or a Win32 error
    public static int SetSddl(string id, string sddl) {
        IntPtr set = SetupDiCreateDeviceInfoList(IntPtr.Zero, IntPtr.Zero);
        if (set == new IntPtr(-1)) return Marshal.GetLastWin32Error();
        try {
            DevInfo d = new DevInfo(); d.cbSize = Marshal.SizeOf(d);
            if (!SetupDiOpenDeviceInfoW(set, id, IntPtr.Zero, 0, ref d)) return Marshal.GetLastWin32Error();
            byte[] b = System.Text.Encoding.Unicode.GetBytes(sddl + "\0");
            if (!SetupDiSetDeviceRegistryPropertyW(set, ref d, 0x18, b, b.Length)) return Marshal.GetLastWin32Error();
            return 0;
        } finally { SetupDiDestroyDeviceInfoList(set); }
    }
}
'@
            }
            $sddl = 'D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GWGR;;;IU)'   # as Windows stores it (GRGW comes back GWGR)
            foreach ($p in $ports) {
                $had = $null
                try { $had = (Get-PnpDeviceProperty -InstanceId $p.InstanceId -KeyName 'DEVPKEY_Device_SecuritySDS' -ErrorAction Stop).Data } catch { }
                if ($had -eq $sddl) { continue }
                $r = [VslopDevSec]::SetSddl($p.InstanceId, $sddl)
                if ($r) { Say "could not open the agent port to the desktop user (error $r)"; $script:failed++ }
                elseif ($p.Present) { $script:portRestart = $true }
            }
            Say 'agent port opened to the desktop user'
        }

        # Start it now in that user's session: a one-off scheduled task as
        # them (works even when an administrator other than the desktop
        # user runs this); Explorer as the fallback
        $started = $false
        if ($user) {
            try {
                $task = 'vslop-agent-start'
                $act = New-ScheduledTaskAction -Execute $exe
                $pri = New-ScheduledTaskPrincipal -UserId $user -LogonType Interactive -RunLevel Limited
                Register-ScheduledTask -TaskName $task -Action $act -Principal $pri -Force | Out-Null
                Start-ScheduledTask -TaskName $task
                Start-Sleep -Seconds 2
                Unregister-ScheduledTask -TaskName $task -Confirm:$false
                $started = $true
            } catch { Say "could not start the agent as ${user}: $($_.Exception.Message)" }
        }
        if (-not $started) { & explorer.exe $exe; $started = $true }

        if ($script:portRestart) {
            Say 'agent installed: restart Windows once; the agent then connects by itself at logon'
            $script:needRestart = $true
        } elseif (-not $port) {
            Say 'NOT CONNECTED: this VM has no agent port: vslop was started without -agent.'
            Say '  Shut Windows down and start vslop with -agent (or -guest-tools, which adds it);'
            Say '  the agent then connects by itself at the next logon.'
        } elseif (-not $log) {
            Say "agent started; cannot tell whether it connected (no desktop user's profile found): see %LOCALAPPDATA%\vslop-agent.log in your session"
        } else {
            # the agent retries the port every 5 s (the driver may only now be binding)
            $ok = $false
            for ($i = 0; $i -lt 40 -and -not $ok; $i++) {
                Start-Sleep -Milliseconds 500
                if (Test-Path $log) {
                    $text = ''
                    try {
                        $fs = [IO.File]::Open($log, 'Open', 'Read', 'ReadWrite')
                        try {
                            if ($fs.Length -lt $logStart) { $logStart = 0 }   # the agent started the log again
                            $fs.Position = $logStart
                            $text = (New-Object IO.StreamReader($fs)).ReadToEnd()
                        } finally { $fs.Close() }
                    } catch { }   # the agent is writing it this moment: next round
                    if ($text -match 'connected to ') { $ok = $true }
                }
            }
            if ($ok) {
                Say "agent connected to vslop (as $user): copy and paste with the host; files from the host go to Downloads\vslop; send files with right-click > Send to > VirtualSlop host"
            } else {
                Say "NOT CONNECTED after 20 s (the port is there). If the vioserial driver was just installed, restart Windows; the agent's log: $log"
            }
        }
    }
}

if ($failed) { Say "finished with $failed problem(s); see above"; exit 1 }
if ($needRestart) { Say 'done. Restart Windows now.' }
else { Say 'done. A restart may be needed for new drivers.' }
