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
#
# Setting the clock (vslop sets the guest's clock after a snapshot load or
# host sleep) needs SeSystemtimePrivilege, which a desktop user does not
# hold. The script grants that one right to that one account (the user at
# the desktop) through LSA, records the account under
# HKLM\SOFTWARE\vslop-tools, and -UninstallAgent takes it back (only from
# the accounts it recorded, and only if the script added it). -NoClock
# skips it. The right takes effect at the user's next logon. Under UAC an
# administrator's everyday (filtered) token does not carry it; a standard
# user's does.
#
# -NoService installs the agent without the vslop-agent-svc service (and
# removes one an earlier run made): the Run-entry agent alone, opening the
# port itself (standalone mode).
# The HCS engine's fast view (vslop -engine hcs, docs/HCS_ENGINE.md): the
# Virtual Display Driver (signed by SignPath Foundation: its catalog and
# driver are checked first, then that signer's certificate goes into the
# machine's TrustedPublisher store so the driver installs silently; test
# signing is never turned on) and the VSlopScreen service (vslop's own
# vslop-screen.exe, unsigned like the agent, in Program Files). Installed
# by default only when this guest runs as an HCS VM (Hyper-V Video is
# there); -Screen installs it under vslop's own engine too, where the
# service stays idle until the VM runs under HCS. -NoScreen skips it.
# -HcsPrep runs hcs-prep.ps1 first (BitLocker check, boot from Hyper-V's
# SCSI, hibernation off: once, before switching the VM to -engine hcs) and
# implies -Screen. -UninstallScreen removes the service, the virtual
# monitor's device and their programs (the driver package stays in the
# driver store; pnputil /delete-driver removes it).
# With it, in an HCS VM, the guest's sound and microphone: App Sandbox
# Virtual Audio, a virtual sound card whose catalog Microsoft signed
# (checked like the virtio drivers'). VSlopScreen's sound process carries
# the sound to the host, which plays it when vslop was started with -audio.
# The card stays off under vslop's own engine. -NoSound skips it;
# -UninstallScreen removes the device too.
param([switch]$NoFs, [switch]$NoGpu, [switch]$NoNet, [switch]$NoAgent, [switch]$NoInput, [switch]$NoDisk,
      [switch]$NoClock, [switch]$NoService, [switch]$UninstallAgent, [switch]$NoScreen, [switch]$Screen, [switch]$HcsPrep, [switch]$UninstallScreen, [switch]$NoSound)
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path

function Say($m) { Write-Host "vslop-tools: $m" }

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) { Say 'run this as Administrator (right-click install.cmd, Run as administrator)'; exit 1 }
if (-not [Environment]::Is64BitOperatingSystem) { Say 'only 64-bit Windows is supported'; exit 1 }

# One user right for one account through LSA (advapi32): Has, Add, Remove;
# each returns a Win32 error (0 = done).
function Use-Lsa {
    if ('VslopLsa' -as [type]) { return }
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class VslopLsa {
    [StructLayout(LayoutKind.Sequential)]
    struct LsaString { public ushort Length; public ushort MaximumLength; public IntPtr Buffer; }
    [StructLayout(LayoutKind.Sequential)]
    struct LsaAttr { public int Length; public IntPtr RootDirectory; public IntPtr ObjectName; public uint Attributes; public IntPtr SecurityDescriptor; public IntPtr SecurityQualityOfService; }
    [DllImport("advapi32.dll")] static extern uint LsaOpenPolicy(IntPtr system, ref LsaAttr attr, uint access, out IntPtr handle);
    [DllImport("advapi32.dll")] static extern uint LsaAddAccountRights(IntPtr h, byte[] sid, LsaString[] rights, uint count);
    [DllImport("advapi32.dll")] static extern uint LsaRemoveAccountRights(IntPtr h, byte[] sid, bool all, LsaString[] rights, uint count);
    [DllImport("advapi32.dll")] static extern uint LsaEnumerateAccountRights(IntPtr h, byte[] sid, out IntPtr rights, out uint count);
    [DllImport("advapi32.dll")] static extern uint LsaFreeMemory(IntPtr p);
    [DllImport("advapi32.dll")] static extern uint LsaClose(IntPtr h);
    [DllImport("advapi32.dll")] static extern int LsaNtStatusToWinError(uint status);
    const uint POLICY_CREATE_ACCOUNT = 0x10, POLICY_LOOKUP_NAMES = 0x800;
    const uint STATUS_OBJECT_NAME_NOT_FOUND = 0xC0000034;
    static uint Open(out IntPtr h) {
        LsaAttr a = new LsaAttr(); a.Length = Marshal.SizeOf(a);
        return LsaOpenPolicy(IntPtr.Zero, ref a, POLICY_CREATE_ACCOUNT | POLICY_LOOKUP_NAMES, out h);
    }
    // 1 the account holds the right itself, 0 not, < 0 -Win32 error
    public static int Has(byte[] sid, string right) {
        IntPtr h; uint st = Open(out h);
        if (st != 0) return -LsaNtStatusToWinError(st);
        try {
            IntPtr list; uint n;
            st = LsaEnumerateAccountRights(h, sid, out list, out n);
            if (st == STATUS_OBJECT_NAME_NOT_FOUND) return 0;
            if (st != 0) return -LsaNtStatusToWinError(st);
            try {
                int size = Marshal.SizeOf(typeof(LsaString));
                for (uint i = 0; i < n; i++) {
                    LsaString s = (LsaString)Marshal.PtrToStructure(new IntPtr(list.ToInt64() + i * size), typeof(LsaString));
                    if (Marshal.PtrToStringUni(s.Buffer, s.Length / 2) == right) return 1;
                }
                return 0;
            } finally { LsaFreeMemory(list); }
        } finally { LsaClose(h); }
    }
    static int Change(byte[] sid, string right, bool add) {
        IntPtr h; uint st = Open(out h);
        if (st != 0) return LsaNtStatusToWinError(st);
        LsaString[] r = new LsaString[1];
        r[0].Buffer = Marshal.StringToHGlobalUni(right);
        r[0].Length = (ushort)(right.Length * 2);
        r[0].MaximumLength = (ushort)(right.Length * 2 + 2);
        try {
            st = add ? LsaAddAccountRights(h, sid, r, 1) : LsaRemoveAccountRights(h, sid, false, r, 1);
            if (!add && st == STATUS_OBJECT_NAME_NOT_FOUND) return 0;
            return st == 0 ? 0 : LsaNtStatusToWinError(st);
        } finally { Marshal.FreeHGlobal(r[0].Buffer); LsaClose(h); }
    }
    public static int Add(byte[] sid, string right) { return Change(sid, right, true); }
    public static int Remove(byte[] sid, string right) { return Change(sid, right, false); }
}
'@
}
function Sid-Bytes($sidText) {
    $s = New-Object Security.Principal.SecurityIdentifier($sidText)
    $b = New-Object byte[] ($s.BinaryLength)
    $s.GetBinaryForm($b, 0)
    return ,$b
}
# The device security descriptor setter (setupapi), used by the agent port
# ACL transaction below and by -UninstallAgent's rollback.
function Use-DevSec {
    if ('VslopDevSec' -as [type]) { return }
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
    // SPDRP_SECURITY_SDS (0x18): the device's security descriptor as SDDL;
    // "" deletes the device's own one (the driver's default applies again).
    // 0 or a Win32 error
    public static int SetSddl(string id, string sddl) {
        IntPtr set = SetupDiCreateDeviceInfoList(IntPtr.Zero, IntPtr.Zero);
        if (set == new IntPtr(-1)) return Marshal.GetLastWin32Error();
        try {
            DevInfo d = new DevInfo(); d.cbSize = Marshal.SizeOf(d);
            if (!SetupDiOpenDeviceInfoW(set, id, IntPtr.Zero, 0, ref d)) return Marshal.GetLastWin32Error();
            byte[] b = sddl.Length == 0 ? null : System.Text.Encoding.Unicode.GetBytes(sddl + "\0");
            if (!SetupDiSetDeviceRegistryPropertyW(set, ref d, 0x18, b, b == null ? 0 : b.Length)) return Marshal.GetLastWin32Error();
            return 0;
        } finally { SetupDiDestroyDeviceInfoList(set); }
    }
    // The current SPDRP_SECURITY_SDS: 0 and the SDDL, "" when the device has
    // none of its own (setupapi says ERROR_INVALID_DATA: the property does
    // not exist - a fresh port, where vioserial's default, SYSTEM and
    // Administrators only, applies); or a Win32 error and null.
    [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool SetupDiGetDeviceRegistryPropertyW(IntPtr set, ref DevInfo d, int prop, out int type, byte[] buf, int len, out int req);
    public static int GetSddl(string id, out string sddl) {
        sddl = null;
        IntPtr set = SetupDiCreateDeviceInfoList(IntPtr.Zero, IntPtr.Zero);
        if (set == new IntPtr(-1)) return Marshal.GetLastWin32Error();
        try {
            DevInfo d = new DevInfo(); d.cbSize = Marshal.SizeOf(d);
            if (!SetupDiOpenDeviceInfoW(set, id, IntPtr.Zero, 0, ref d)) return Marshal.GetLastWin32Error();
            int type, req;
            byte[] b = new byte[8192];
            if (!SetupDiGetDeviceRegistryPropertyW(set, ref d, 0x18, out type, b, b.Length, out req)) {
                int e = Marshal.GetLastWin32Error();
                if (e == 13) { sddl = ""; return 0; }   // ERROR_INVALID_DATA: no SDDL of its own
                return e;
            }
            if (req < 0 || req > b.Length) return 122;   // ERROR_INSUFFICIENT_BUFFER
            sddl = System.Text.Encoding.Unicode.GetString(b, 0, req).TrimEnd('\0');
            return 0;
        } finally { SetupDiDestroyDeviceInfoList(set); }
    }
}
'@
}
$toolsKey = 'HKLM:\SOFTWARE\vslop-tools'
$clockRight = 'SeSystemtimePrivilege'
$svcName = 'vslop-agent-svc'

if ($UninstallAgent) {
    # What the agent part of this script added: the program, its logon
    # entry, and the clock right for the accounts recorded when it was
    # granted. Drivers, WinFsp and the shared-folder service stay.
    $failed = 0
    Get-Process -Name 'vslop-agent' -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    Remove-ItemProperty -Path 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Run' -Name 'vslop-agent' -ErrorAction SilentlyContinue
    $dir = Join-Path (Join-Path $env:ProgramFiles 'vslop-tools') 'agent'
    if (Test-Path $dir) { Start-Sleep -Milliseconds 500; Remove-Item -Recurse -Force $dir }
    $sids = @()
    try { $sids = @((Get-ItemProperty -Path $toolsKey -Name 'ClockRightSids' -ErrorAction Stop).ClockRightSids) } catch { }
    if ($sids.Count) { Use-Lsa }
    foreach ($sid in $sids) {
        if ($sid -notmatch '^S-1-(5-21|12-1)-[0-9-]+$') { Say "skipped a recorded account that is not a local or domain user: $sid"; continue }
        $r = [VslopLsa]::Remove((Sid-Bytes $sid), $clockRight)
        if ($r) { Say "could not take back the clock right from $sid (error $r)"; $failed++ }
        else { Say "took back the right to set the clock from $sid" }
    }
    if (-not $failed) { Remove-ItemProperty -Path $toolsKey -Name 'ClockRightSids' -ErrorAction SilentlyContinue }
    # The service (0.5): stop and delete it, take back the two rights from
    # the service's own SID (only the ones recorded when granted)
    $svc = Get-Service -Name $svcName -ErrorAction SilentlyContinue
    if ($svc) {
        Stop-Service $svcName -Force -ErrorAction SilentlyContinue
        & sc.exe delete $svcName | Out-Null
        Say "service $svcName removed"
    }
    $svcRights = @()
    try { $svcRights = @((Get-ItemProperty -Path $toolsKey -Name 'SvcRights' -ErrorAction Stop).SvcRights) } catch { }
    if ($svcRights.Count) { Use-Lsa }
    foreach ($line in $svcRights) {
        $parts = $line -split '\|', 2
        if ($parts.Count -ne 2) { continue }
        $sid, $right = $parts[0], $parts[1]
        if ($sid -notmatch '^S-1-5-80-[0-9-]+$') { Say "skipped a recorded account that is not a service SID: $sid"; continue }
        $r = [VslopLsa]::Remove((Sid-Bytes $sid), $right)
        if ($r) { Say "could not take back $right from $sid (error $r)"; $failed++ }
        else { Say "took back $right from the service account" }
    }
    if (-not $failed) { Remove-ItemProperty -Path $toolsKey -Name 'SvcRights' -ErrorAction SilentlyContinue }
    # Roll the agent-port ACLs back to exactly what this installer recorded
    # before it first changed them ("" recorded: the port had no SDDL of its
    # own; deleting it gives the port back to SYSTEM and Administrators)
    $aclSub = "$toolsKey\PortAcl"
    if (Test-Path $aclSub) {
        Use-DevSec
        $aclFailed = 0
        foreach ($v in (Get-ItemProperty -Path $aclSub).PSObject.Properties) {
            if ($v.Name -like 'PS*') { continue }
            $was = [string]$v.Value
            $r = [VslopDevSec]::SetSddl($v.Name, $was)
            if ($r -eq 13 -and $was -eq '') { $r = 0 }   # nothing of its own to delete
            if ($r) { Say "could not restore the port ACL of $($v.Name) (error $r)"; $aclFailed++ }
            elseif ($was -eq '') { Say "gave the port $($v.Name) back to its driver's default ACL (SYSTEM and Administrators)" }
            else { Say "restored the port ACL of $($v.Name)" }
        }
        # the records go only once every port is back (a run again retries)
        if (-not $aclFailed) {
            Remove-Item -Path $aclSub -Recurse -Force -ErrorAction SilentlyContinue
            Remove-ItemProperty -Path $toolsKey -Name 'PortAclBy' -ErrorAction SilentlyContinue
        }
        $failed += $aclFailed
    }
    Say 'guest agent removed (the Send to entry goes with each user''s SendTo folder: delete "VirtualSlop host" there)'
    if ($failed) { exit 1 }
    exit 0
}

if ($UninstallScreen) {
    $sdir = Join-Path (Join-Path $env:ProgramFiles 'vslop-tools') 'screen'
    $sexe = Join-Path $sdir 'vslop-screen.exe'
    $failed = 0
    if (Test-Path $sexe) { & $sexe -uninstall | Out-Host }
    elseif (Get-Service -Name 'VSlopScreen' -ErrorAction SilentlyContinue) { & sc.exe delete VSlopScreen | Out-Null }
    $vdd = Join-Path $sdir 'vslop-vdd.exe'
    if (Test-Path $vdd) { & $vdd off | Out-Null; & $vdd remove | Out-Host; & $vdd sound-remove | Out-Host }
    if (Get-Service -Name 'VSlopScreen' -ErrorAction SilentlyContinue) { Say 'the VSlopScreen service is still there'; $failed++ }
    else { Remove-Item -Recurse -Force (Join-Path (Join-Path $env:ProgramFiles 'vslop-tools') 'screen'), (Join-Path (Join-Path $env:ProgramFiles 'vslop-tools') 'vdd'), (Join-Path (Join-Path $env:ProgramFiles 'vslop-tools') 'vad') -ErrorAction SilentlyContinue }
    Say 'fast view and virtual sound card removed (the SignPath certificate stays in TrustedPublisher; the driver packages in the driver store)'
    if ($failed) { exit 1 }
    exit 0
}

if ($HcsPrep) {
    & (Join-Path $here 'hcs-prep.ps1')
    if ($LASTEXITCODE -ne 0) { Say 'hcs-prep stopped (see above): nothing else installed'; exit 1 }
    $Screen = $true
}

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

function Move-Retry($from, $to) {      # a virus scanner may hold either for a moment
    for ($i = 0; ; $i++) {
        try { Move-Item $from $to -ErrorAction Stop; return }
        catch { if ($i -ge 9) { throw }; Start-Sleep -Milliseconds 500 }
    }
}
function Remove-OldProgram($exe) {     # only while $exe is there: else a renamed one may be all there is
    if (Test-Path $exe) { Get-ChildItem -Path "$exe.old-*" -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction SilentlyContinue }
}
# $new takes the place of $exe, whose program may still run although its
# service says it has stopped: Windows deletes or overwrites no running
# program's file, but renames it. The renamed one goes now, or with the next
# install. If $new cannot take its place, the old one is put back.
function Set-RunningFile($new, $exe) {
    Remove-OldProgram $exe
    $old = "$exe.old-" + [Guid]::NewGuid().ToString('N').Substring(0, 8)
    try {
        if (Test-Path $exe) { Move-Retry $exe $old }
        Move-Retry $new $exe
    } catch {
        Say "$(Split-Path -Leaf $exe): $($_.Exception.Message)"
        if (-not (Test-Path $exe) -and (Test-Path $old)) {
            try { Move-Retry $old $exe } catch { Say "the old program could not be put back: it is $old" }
        }
        Remove-Item -Force $new -ErrorAction SilentlyContinue
        return $false
    }
    Remove-Item -Force $old -ErrorAction SilentlyContinue
    return $true
}

# The program $src from the disc to $exe, which may be running. Never ends
# the install: $false when $exe is not the new one afterwards.
function Install-Program($src, $exe) {
    $new = "$exe.new"
    try {
        Copy-Item -Force $src $new -ErrorAction Stop
        (Get-Item $new -ErrorAction Stop).Attributes = 'Normal'      # files copied off a CD are read-only
        if ((Test-Path $exe) -and (Get-FileHash $exe -ErrorAction Stop).Hash -eq (Get-FileHash $new -ErrorAction Stop).Hash) {
            Remove-Item -Force $new -ErrorAction SilentlyContinue      # the same one
            Remove-OldProgram $exe
            return $true
        }
    } catch {
        Say "$(Split-Path -Leaf $exe): $($_.Exception.Message)"
        Remove-Item -Force $new -ErrorAction SilentlyContinue
        return $false
    }
    return (Set-RunningFile $new $exe)
}

# Two files with the same contents; $false when one cannot be read
function Test-SameFile($a, $b) {
    $x = Get-FileHash $a -ErrorAction SilentlyContinue; $y = Get-FileHash $b -ErrorAction SilentlyContinue
    return [bool]($x -and $y -and $x.Hash -eq $y.Hash)
}

# Stops a service and waits at most $seconds (Stop-Service alone waits
# without end for one that hangs). $false when it still has not stopped.
function Stop-ServiceFor($name, $seconds) {
    $s = Get-Service -Name $name -ErrorAction SilentlyContinue
    if (-not $s -or $s.Status -eq 'Stopped') { return $true }
    try {
        if ($s.Status -ne 'StopPending') { Stop-Service -InputObject $s -Force -NoWait -ErrorAction Stop }
        $s.WaitForStatus('Stopped', [TimeSpan]::FromSeconds($seconds))
        return $true
    } catch { Say "the $name service did not stop ($($_.Exception.Message))"; return $false }
}

# Stops a running agent (an older disc's, or this one's): the service first
# (the SCM would see its process die), then every user's Run-entry agent.
# $false when one still runs afterwards.
function Stop-Agent {
    if (-not (Stop-ServiceFor $svcName 20)) { Say 'ending its process' }
    $procs = @(Get-Process -Name 'vslop-agent' -ErrorAction SilentlyContinue)
    if ($procs) {
        $procs | Stop-Process -Force -ErrorAction SilentlyContinue
        $procs | Wait-Process -Timeout 10 -ErrorAction SilentlyContinue
    }
    $left = @(Get-Process -Name 'vslop-agent' -ErrorAction SilentlyContinue)
    if ($left) { Say "the old guest agent could not be stopped (process $($left.Id -join ', '))"; return $false }
    return $true
}

# The agent's program from the disc into place, over a running one too.
# $false when there is no agent afterwards, neither the new nor the old one.
function Install-AgentProgram($src, $exe) {
    $stopped = Stop-Agent
    if (Install-Program $src $exe) {
        if (-not $stopped) { Say 'the new guest agent is in place; the old one runs until Windows restarts'; $script:needRestart = $true }
        return $true
    }
    $script:failed++
    if (Test-Path $exe) { Say 'the old vslop-agent.exe could not be replaced; it stays in use'; return $true }
    Say 'vslop-agent.exe could not be copied: no guest agent installed'
    return $false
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
            $exe = Join-Path $dst 'virtiofs.exe'
            (Get-Item $new).Attributes = 'Normal'      # files copied off a CD are read-only
            if (-not (Test-Path $exe)) { Move-Item $new $exe }
            elseif ((Get-FileHash $exe).Hash -eq (Get-FileHash $new).Hash) { Remove-Item -Force $new }   # the same one: left running
            else {
                if ($svc) { Stop-Service VirtioFsSvc -Force -ErrorAction SilentlyContinue }
                if (-not (Set-RunningFile $new $exe)) { Say 'shared folders: the old virtiofs.exe could not be replaced; it stays in use'; $failed++ }
            }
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
# virtio-mem (vslop -mem-max; harmless without it): viomem, for changing the
# VM's memory while Windows runs
Install-Driver 'viomem'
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

# An HCS VM (Hyper-V's synthetic video): the agent talks over the Hyper-V
# socket there, not vslop's virtio-serial port (0.7.0's agent does both)
$hcsGuest = [bool](Get-PnpDevice -Class Display -ErrorAction SilentlyContinue | Where-Object { $_.FriendlyName -like '*Hyper-V Video*' })
if (-not $NoAgent) {
    # Clipboard and file transfer with the host (vslop -agent, or -guest-tools):
    # the vioserial driver and vslop-agent.exe, started at logon
    Install-Driver 'vioserial'
    $src = Join-Path $here 'agent\vslop-agent.exe'
    $dst = Join-Path $safe 'agent'
    $exe = Join-Path $dst 'vslop-agent.exe'
    New-Item -ItemType Directory -Force -Path $dst | Out-Null
    if (-not (Test-Path $src)) { Say 'no vslop-agent.exe on the disc'; $failed++ }
    elseif (Install-AgentProgram $src $exe) {
        Set-ItemProperty -Path 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Run' -Name 'vslop-agent' -Value "`"$exe`" --interactive"
        Say 'guest agent: starts at every logon'

        # The service (0.5, one binary with --service): created LAST, so a
        # failed service install leaves the Run-entry agent working
        # standalone. It runs under its own virtual account and gets exactly
        # the two rights it needs - granted to that SID only, never to a
        # shared account or group - recorded for -UninstallAgent.
        #
        # Not made with one "sc.exe create ... binPath= ..." line: the path
        # with its argument ("C:\Program Files\...\vslop-agent.exe" --service)
        # has a space outside its quotes, so Windows PowerShell 5.1 wraps it
        # in quotes again without escaping the inner ones; sc.exe then got
        # binPath= C:\Program and a stray argument, printed its usage and
        # failed with 1639. New-Service hands the path to CreateService as it
        # is; sc.exe config sets the virtual account and delayed autostart
        # with values that hold no quotes (PowerShell 5.1 and 7 pass them
        # alike). The service is made with manual start and only started
        # once it verifiably runs the agent under its own account: never as
        # LocalSystem, the account New-Service gives it at first.
        $svcPath = "`"$exe`" --service"
        $svcAccount = "NT SERVICE\$svcName"
        function Test-AgentService {
            $c = Get-CimInstance Win32_Service -Filter "Name='$svcName'" -ErrorAction SilentlyContinue
            return [bool]($c -and $c.PathName -eq $svcPath -and $c.StartName -eq $svcAccount)
        }
        function Remove-AgentService($why) {
            Stop-ServiceFor $svcName 20 | Out-Null
            $o = & sc.exe delete $svcName
            if ($LASTEXITCODE -ne 0) { $o | Out-Host }
            Start-Sleep -Milliseconds 500
            if (Get-Service -Name $svcName -ErrorAction SilentlyContinue) {
                Say "${why}: could not delete the $svcName service now; restart Windows and run this again"
                $script:failed++
                return $false
            }
            return $true
        }
        # $true when the service runs, or will after a restart: the old one
        # that hangs while stopping must not be waited for or deleted (it
        # would be gone after the restart)
        function Start-AgentService {
            $s = Get-Service -Name $svcName -ErrorAction SilentlyContinue
            if ($s -and $s.Status -eq 'StopPending') {
                Say "the old $svcName service is still stopping: the new one starts when Windows restarts"
                $script:needRestart = $true
                return $true
            }
            Start-Service $svcName -ErrorAction SilentlyContinue
            $s = Get-Service -Name $svcName -ErrorAction SilentlyContinue
            if (-not $s -or $s.Status -ne 'Running') { return $false }
            Say "$svcName running: after the restart of Windows it owns the agent port; clock sync and shutdown then work with no user logged on"
            return $true
        }
        $svc = Get-Service -Name $svcName -ErrorAction SilentlyContinue
        $svcOk = $false
        if ($NoService) {
            if ($svc) { if (Remove-AgentService 'service removed (-NoService)') { Say "service $svcName removed (-NoService): the Run-entry agent works standalone" } }
        } else {
            if ($svc -and -not (Test-AgentService)) {
                # e.g. half made by an older disc, or pointing elsewhere: never start it as it is
                Say "the existing $svcName service does not run $svcPath as ${svcAccount}: making it again"
                if (Remove-AgentService 'old service not replaced') { $svc = $null }
            }
            if (-not $svc) {
                Say "creating the $svcName service (delayed autostart, own virtual account)"
                try {
                    New-Service -Name $svcName -BinaryPathName $svcPath -DisplayName 'vslop guest agent service' -StartupType Manual -ErrorAction Stop | Out-Null
                    $o = & sc.exe config $svcName obj= $svcAccount start= delayed-auto
                    if ($LASTEXITCODE -ne 0) { $o | Out-Host; throw "sc.exe config failed ($LASTEXITCODE)" }
                } catch {
                    Say "could not create the service ($($_.Exception.Message)): the Run-entry agent keeps working standalone"
                    if (Get-Service -Name $svcName -ErrorAction SilentlyContinue) { Remove-AgentService 'half-made service' | Out-Null }
                }
            } else {
                $o = & sc.exe config $svcName start= delayed-auto
                if ($LASTEXITCODE -ne 0) { $o | Out-Host }
            }
            $svc = Get-Service -Name $svcName -ErrorAction SilentlyContinue
            $svcOk = $svc -and (Test-AgentService)
            if ($svc -and -not $svcOk) {
                Say "the $svcName service does not verify (program path or account): removing it"
                Remove-AgentService 'unverified service' | Out-Null
            }
        }
        # The service SID (S-1-5-80-...) can be looked up only once the
        # service exists
        $svcSid = $null
        if ($svcOk) {
            try { $svcSid = (New-Object Security.Principal.NTAccount($svcAccount)).Translate([Security.Principal.SecurityIdentifier]).Value } catch { }
            if ($svcSid -notmatch '^S-1-5-80-[0-9-]+$') {
                Say "cannot look up the service account's SID: removing the service (standalone mode)"
                Remove-AgentService 'no service SID' | Out-Null
                $svcOk = $false; $svcSid = $null
            }
        }
        if ($svcOk) {
            Use-Lsa
            foreach ($right in @('SeShutdownPrivilege', $clockRight)) {
                $has = [VslopLsa]::Has((Sid-Bytes $svcSid), $right)
                if ($has -lt 0) { Say "could not read the rights of the service account (error $(-$has))"; $failed++ }
                elseif ($has -eq 1) { Say "the service account may already $right (left as it is)" }
                else {
                    $r = [VslopLsa]::Add((Sid-Bytes $svcSid), $right)
                    if ($r) { Say "could not grant $right to the service account (error $r)"; $failed++ }
                    else {
                        if (-not (Test-Path $toolsKey)) { New-Item -Path $toolsKey -Force | Out-Null }
                        $old = @()
                        try { $old = @((Get-ItemProperty -Path $toolsKey -Name 'SvcRights' -ErrorAction Stop).SvcRights) } catch { }
                        New-ItemProperty -Path $toolsKey -Name 'SvcRights' -PropertyType MultiString -Value (@($old + "$svcSid|$right") | Select-Object -Unique) -Force | Out-Null
                        Say "granted the service account $right (recorded; -UninstallAgent takes it back)"
                    }
                }
            }
            if (Start-AgentService) { $svc = Get-Service -Name $svcName -ErrorAction SilentlyContinue }
            else {
                # Left installed it would start at the next boot and take the
                # interactive agent onto its pipe while the port stays open
                # to interactive users only: neither could reach vslop
                Say "the service did not start: removing it; the Run-entry agent works standalone (its log: $env:ProgramData\vslop-agent-svc.log, and the System event log)"
                Remove-AgentService 'service did not start' | Out-Null
                $svc = $null
            }
        } else { $svc = $null }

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
        # SPDRP_SECURITY_SDS, kept in the device's registry key, which
        # Windows applies to the port each time it starts it, at every boot).
        # Not restarted here: on WHP (Windows 11 23H2) a port restarted with
        # pnputil connected and then failed every read with error 995 until
        # Windows restarted, so a changed setting asks for a restart of
        # Windows instead. Ports this VM has not had yet (vslop started
        # without -agent) get it when this script runs again.
        $ports = @(Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -like '*\VIOSERIALPORT\*' })
        if ($ports) {
            Use-DevSec
            # With the service running it owns the port: grant the service's
            # own SID instead of the interactive-users group. Without the
            # service, interactive users (standalone mode: whoever is at the
            # desktop runs the Run-entry agent; services, batch and network
            # logons and other non-interactive accounts stay out). Either
            # way the previous SDDL is recorded first (marker-owned
            # transaction: the first record is the port's own, never
            # overwritten; -UninstallAgent restores it).
            $svcRunning = [bool]($svc -and $svc.Status -eq 'Running' -and $svcSid)
            $sddl = if ($svcRunning) { "D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;$svcSid)" }
                    else { 'D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GWGR;;;IU)' }   # as Windows stores it (GRGW comes back GWGR)
            # SDDL compare with Windows' normalisation (GRGW is stored GWGR)
            function Norm-Sddl($s) { return ($s -replace 'GWGR', 'GRGW').ToUpperInvariant() }
            $changed = 0; $same = 0
            foreach ($p in $ports) {
                # read the current ACL via setupapi (authoritative): "" is a
                # port with no SDDL of its own (a fresh one: the driver's
                # default applies). If it cannot be read, fail closed: leave
                # this port exactly as it is. (Until this version a fresh
                # port read as "cannot be read" and was skipped without a
                # word in standalone mode, so it was never opened: the agent
                # got "access denied" at every logon.)
                $had = $null
                $r = [VslopDevSec]::GetSddl($p.InstanceId, [ref]$had)
                if ($r -or $null -eq $had) {
                    Say "cannot read the current port ACL of $($p.InstanceId) (error $r): leaving it unchanged"
                    $script:failed++
                    continue
                }
                if ($had -and (Norm-Sddl $had) -eq (Norm-Sddl $sddl)) { $same++; continue }
                # record the previous SDDL verbatim BEFORE changing it; a
                # crash mid-way resumes from the record
                $aclSub = "$toolsKey\PortAcl"
                if (-not (Test-Path $aclSub)) {
                    if (-not (Test-Path $toolsKey)) { New-Item -Path $toolsKey -Force | Out-Null }
                    New-Item -Path $aclSub -Force | Out-Null
                    New-ItemProperty -Path $toolsKey -Name 'PortAclBy' -Value 'install.ps1' -Force | Out-Null
                }
                if ($null -eq (Get-ItemProperty -Path $aclSub -Name $p.InstanceId -ErrorAction SilentlyContinue)) {
                    New-ItemProperty -Path $aclSub -Name $p.InstanceId -PropertyType String -Value $had -Force | Out-Null
                }
                $r = [VslopDevSec]::SetSddl($p.InstanceId, $sddl)
                if ($r) { Say "could not set the agent port ACL of $($p.InstanceId) (error $r)"; $script:failed++; continue }
                # verify the read-back; on mismatch restore the previous SDDL and fail closed
                $back = $null
                $r = [VslopDevSec]::GetSddl($p.InstanceId, [ref]$back)
                if ($r -or $null -eq $back -or (Norm-Sddl $back) -ne (Norm-Sddl $sddl)) {
                    Say "the new port ACL of $($p.InstanceId) did not verify (read back: '$back'): restoring the previous one"
                    [VslopDevSec]::SetSddl($p.InstanceId, $had) | Out-Null
                    $script:failed++
                    continue
                }
                $changed++
                if ($p.Present) { $script:portRestart = $true }
            }
            $who = if ($svcRunning) { 'the vslop-agent-svc service account' } else { 'interactive users (standalone mode; no service running)' }
            if ($changed) { Say "agent port given to $who on $changed port(s); previous ACL recorded for -UninstallAgent, read-back verified" }
            elseif ($same) { Say "agent port already open to $who" }
        }

        # The right to set the clock, for that one account (see the top)
        if (-not $NoClock) {
            $csid = $null
            if ($user) { try { $csid = (New-Object Security.Principal.NTAccount($user)).Translate([Security.Principal.SecurityIdentifier]).Value } catch { } }
            if (-not $csid) { Say 'clock right not granted: no user at the desktop (run this again from their session)' }
            elseif ($csid -notmatch '^S-1-(5-21|12-1)-[0-9-]+$') { Say "clock right not granted: $user is not a local or domain user" }
            else {
                Use-Lsa
                $b = Sid-Bytes $csid
                $has = [VslopLsa]::Has($b, $clockRight)
                if ($has -lt 0) { Say "could not read the rights of $user (error $(-$has))"; $failed++ }
                elseif ($has -eq 1) { Say "$user may already set the clock (left as it is)" }   # granted before, by this script or a policy
                else {
                    $r = [VslopLsa]::Add($b, $clockRight)
                    if ($r) { Say "could not let $user set the clock (error $r)"; $failed++ }
                    else {
                        $old = @()
                        try { $old = @((Get-ItemProperty -Path $toolsKey -Name 'ClockRightSids' -ErrorAction Stop).ClockRightSids) } catch { }
                        if (-not (Test-Path $toolsKey)) { New-Item -Path $toolsKey -Force | Out-Null }
                        New-ItemProperty -Path $toolsKey -Name 'ClockRightSids' -PropertyType MultiString -Value (@($old + $csid) | Select-Object -Unique) -Force | Out-Null
                        Say "granted $user the right to set the clock ($clockRight), so vslop can set it after a snapshot load or host sleep; from the next logon. Not for an administrator under UAC. install.cmd -UninstallAgent takes it back; -NoClock skips it"
                    }
                }
            }
        }

        # Start it now in that user's session: a one-off scheduled task as
        # them (works even when an administrator other than the desktop
        # user runs this); Explorer as the fallback
        $started = $false
        if ($user) {
            try {
                $task = 'vslop-agent-start'
                $act = New-ScheduledTaskAction -Execute $exe -Argument '--interactive'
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
        } elseif (-not $port -and -not $hcsGuest) {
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
                if ($hcsGuest) { Say "NOT CONNECTED after 20 s over the Hyper-V socket (an HCS VM). Is vslop started with the guest agent on (not -agent off)? The agent's log: $log" }
                else { Say "NOT CONNECTED after 20 s (the port is there). If the vioserial driver was just installed, restart Windows; the agent's log: $log" }
            }
        }
    }
}

# An HCS VM: Hyper-V's synthetic video is there
$inHcs = [bool](Get-PnpDevice -Class Display -ErrorAction SilentlyContinue | Where-Object { $_.FriendlyName -like '*Hyper-V Video*' })
if (-not $NoScreen -and -not $Screen -and -not $inHcs) {
    Say 'fast view for -engine hcs: skipped (not an HCS VM; install.cmd -Screen installs it anyway, -HcsPrep prepares the switch)'
}
if (-not $NoScreen -and ($Screen -or $inHcs)) {
    $vsrc = Join-Path $here 'vdd'
    $ssrc = Join-Path $here 'screen'
    $vdst = Join-Path $safe 'vdd'
    $sdst = Join-Path $safe 'screen'
    $files = @('MttVDD.inf', 'MttVDD.cat', 'MttVDD.dll', 'vdd_settings.xml', 'LICENSE-VirtualDisplayDriver.txt', 'NOTICE-Microsoft-samples.txt')
    $missing = @($files | Where-Object { -not (Test-Path (Join-Path $vsrc $_)) }) +
               @('vslop-screen.exe', 'vslop-vdd.exe' | Where-Object { -not (Test-Path (Join-Path $ssrc $_)) })
    if ($missing) { Say "fast view: missing on the disc: $($missing -join ', ')"; $failed++ }
    else {
        # copied first, then checked where only Administrators can write
        New-Item -ItemType Directory -Force -Path $vdst, $sdst | Out-Null
        foreach ($f in $files) { Copy-Item -Force (Join-Path $vsrc $f) $vdst; (Get-Item (Join-Path $vdst $f)).Attributes = 'Normal' }
        $cat = Join-Path $vdst 'MttVDD.cat'
        $signPath = '*SignPath Foundation*'
        if (-not (Test-Signed $cat $signPath) -or -not (Test-Signed (Join-Path $vdst 'MttVDD.dll') $signPath)) { $failed++ }
        else {
            # the catalog's own signer, just checked, into TrustedPublisher:
            # nothing else from the disc is trusted this way
            $signer = (Get-AuthenticodeSignature -FilePath $cat).SignerCertificate
            $store = New-Object Security.Cryptography.X509Certificates.X509Store 'TrustedPublisher', 'LocalMachine'
            $store.Open('ReadWrite')
            if (-not ($store.Certificates | Where-Object { $_.Thumbprint -eq $signer.Thumbprint })) {
                $store.Add($signer)
                Say "TrustedPublisher: added $($signer.Subject) ($($signer.Thumbprint)) for the Virtual Display Driver"
            }
            $store.Close()
            # its settings, read by the driver when it starts: one monitor,
            # rendered on the GPU partition's adapter (NVIDIA when there),
            # 1920x1080 and 1600x900 up to 165 Hz. C:\VirtualDisplayDriver
            # is where the driver looks; only Administrators may change it.
            $nv = (Get-CimInstance Win32_VideoController -ErrorAction SilentlyContinue | Where-Object { $_.Name -match 'NVIDIA|AMD|Radeon|Intel' -and $_.Name -notmatch 'Hyper-V|Basic' } | Select-Object -First 1).Name
            if (-not $nv) { $nv = 'default' }
            $x = Get-Content -Raw (Join-Path $vdst 'vdd_settings.xml')
            $x = $x -replace '<count>\d+</count>', '<count>1</count>'
            $x = $x -replace '<friendlyname>[^<]*</friendlyname>', "<friendlyname>$([Security.SecurityElement]::Escape($nv))</friendlyname>"
            $rates = (60, 120, 144, 160, 165 | ForEach-Object { "        <g_refresh_rate>$_</g_refresh_rate>" }) -join "`r`n"
            $x = $x -replace '(?s)(<global>).*?(</global>)', "`$1`r`n$rates`r`n    `$2"
            $res = ((1920, 1080), (1600, 900) | ForEach-Object { "        <resolution>`r`n            <width>$($_[0])</width>`r`n            <height>$($_[1])</height>`r`n            <refresh_rate>144</refresh_rate>`r`n        </resolution>" }) -join "`r`n"
            $x = $x -replace '(?s)(<resolutions>).*?(</resolutions>)', "`$1`r`n$res`r`n    `$2"
            $vset = 'C:\VirtualDisplayDriver'
            New-Item -ItemType Directory -Force $vset | Out-Null
            & icacls.exe $vset /inheritance:r /grant:r '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-544:(OI)(CI)F' '*S-1-5-32-545:(OI)(CI)RX' | Out-Null
            [IO.File]::WriteAllText((Join-Path $vset 'vdd_settings.xml'), $x, (New-Object Text.UTF8Encoding $false))
            Say "Virtual Display Driver settings: render adapter '$nv'"

            # the service's programs: when they differ from the disc's, the old
            # service is stopped first (it hands the screen back to Hyper-V
            # Video: the host window shows the boot view meanwhile), then
            # they are replaced and the service started again below
            $sexe = Join-Path $sdst 'vslop-screen.exe'
            $newer = @('vslop-screen.exe', 'vslop-vdd.exe' | Where-Object { -not (Test-SameFile (Join-Path $ssrc $_) (Join-Path $sdst $_)) })
            $svcScreen = Get-Service -Name 'VSlopScreen' -ErrorAction SilentlyContinue
            if ($newer -and $svcScreen -and $svcScreen.Status -ne 'Stopped') {
                Say 'fast view: stopping the old VSlopScreen service (the screen may flicker or go black for a few seconds)'
                try {
                    Stop-Service -InputObject $svcScreen -Force -NoWait -ErrorAction Stop
                    $svcScreen.WaitForStatus('Stopped', [TimeSpan]::FromSeconds(40))
                    Get-Process -Name 'vslop-screen', 'vslop-vdd' -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
                    Start-Sleep -Milliseconds 500   # its files let go
                } catch { Say "the old service did not stop ($($_.Exception.Message)): its new programs are staged; restart Windows"; $needRestart = $true }
                $svcScreen.Refresh()
            }
            if ($newer -and $svcScreen -and $svcScreen.Status -ne 'Stopped' -and (Test-Path $sexe)) {
                # the staged folder's contract (docs/HCS_ENGINE.md): SYSTEM and
                # Administrators only, files owned by one of them, or the
                # service refuses them
                $vsd = Join-Path $env:ProgramData 'VirtualSlop'
                $stage = Join-Path $vsd 'staged\screen'
                New-Item -ItemType Directory -Force $stage | Out-Null
                & icacls.exe $vsd /inheritance:r /grant:r '*S-1-5-18:(OI)(CI)F' '*S-1-5-32-544:(OI)(CI)F' | Out-Null
                foreach ($f in 'vslop-screen.exe', 'vslop-vdd.exe') {
                    if (-not (Test-SameFile (Join-Path $ssrc $f) (Join-Path $sdst $f))) {
                        # a half-copied or still used one must not end the install
                        try {
                            Copy-Item -Force (Join-Path $ssrc $f) $stage -ErrorAction Stop
                            & icacls.exe (Join-Path $stage $f) /setowner '*S-1-5-32-544' | Out-Null
                            Say "fast view: $f staged for the service's next start"
                        } catch {
                            Say "fast view: $f could not be staged ($($_.Exception.Message)); the old one stays in use"; $failed++
                            Remove-Item -Force (Join-Path $stage $f) -ErrorAction SilentlyContinue
                        }
                    }
                }
            } elseif ($newer) {
                foreach ($f in 'vslop-screen.exe', 'vslop-vdd.exe') {
                    if (-not (Install-Program (Join-Path $ssrc $f) (Join-Path $sdst $f))) { Say "fast view: $f could not be replaced"; $failed++ }
                    elseif (Test-Path "$(Join-Path $sdst $f).old-*") { $needRestart = $true }   # the old one still runs
                }
            }
            $vdd = Join-Path $sdst 'vslop-vdd.exe'
            if (-not (Test-Path $vdd) -or -not (Test-Path $sexe)) { Say 'fast view: its programs are missing: not installed'; $failed++ }
            else {
                $st = (& $vdd status 2>&1) -join "`n"
                if ($st -match 'status: [1-9]') { Say 'Virtual Display Driver: installed already' }
                else {
                    Say 'installing the Virtual Display Driver (root device Root\MttVDD)'
                    & $vdd install (Join-Path $vdst 'MttVDD.inf') | Out-Host
                    if ($LASTEXITCODE -ne 0) { Say "Virtual Display Driver install failed ($LASTEXITCODE)"; $failed++ }
                }
                # off until the service turns it on in an HCS VM
                if (-not $inHcs) { & $vdd disable | Out-Null }
                # the virtual sound card; its failure leaves the fast view alone
                if (-not $NoSound) {
                    $asrc = Join-Path $here 'vad'
                    $adst = Join-Path $safe 'vad'
                    $afiles = @('AppSandboxVAD.inf', 'AppSandboxVAD.cat', 'AppSandboxVAD.sys', 'LICENSE-AppSandbox.txt', 'NOTICE-Microsoft-samples.txt')
                    $amissing = @($afiles | Where-Object { -not (Test-Path (Join-Path $asrc $_)) })
                    if ($amissing) { Say "sound: missing on the disc: $($amissing -join ', ')"; $failed++ }
                    else {
                        New-Item -ItemType Directory -Force -Path $adst | Out-Null
                        foreach ($f in $afiles) { Copy-Item -Force (Join-Path $asrc $f) $adst; (Get-Item (Join-Path $adst $f)).Attributes = 'Normal' }
                        if (-not (Test-Signed (Join-Path $adst 'AppSandboxVAD.cat') $msHw)) { $failed++ }
                        else {
                            $ainf = Join-Path $adst 'AppSandboxVAD.inf'
                            $ver = ([regex]::Match([IO.File]::ReadAllText($ainf), '(?m)^\s*DriverVer\s*=\s*[^,]*,\s*([0-9.]+)')).Groups[1].Value
                            $ast = (& $vdd sound-status 2>&1) -join "`n"
                            $have = (Get-PnpDevice -Class MEDIA -ErrorAction SilentlyContinue | Where-Object { $_.HardwareID -contains 'Root\AppSandboxVAD' } | Select-Object -First 1 |
                                     Get-PnpDeviceProperty -KeyName 'DEVPKEY_Device_DriverVersion' -ErrorAction SilentlyContinue).Data
                            if ($ast -match 'status: [1-9]' -and $have -eq $ver) { Say "virtual sound card: $ver installed already" }
                            else {
                                Say "installing the virtual sound card (App Sandbox Virtual Audio $ver, root device Root\AppSandboxVAD)"
                                & $vdd sound-install $ainf | Out-Host
                                if ($LASTEXITCODE -ne 0) { Say "virtual sound card: install failed ($LASTEXITCODE): no sound from this guest; the rest is not affected"; $failed++ }
                            }
                            if (-not $inHcs) { & $vdd sound-disable | Out-Null }
                        }
                    }
                }
                $p = Start-Process $sexe -ArgumentList '-install' -Wait -PassThru -WindowStyle Hidden
                if ($p.ExitCode -ne 0) { Say "the VSlopScreen service could not be installed ($($p.ExitCode))"; $failed++ }
                elseif ($inHcs) { Say 'VSlopScreen service installed and started: the host window switches to the fast view once it has a picture' }
                else { Say 'VSlopScreen service installed: idle here, it starts the fast view when the VM runs with -engine hcs' }
            }
        }
    }
}

if ($failed) { Say "finished with $failed problem(s); see above$(if ($needRestart) { '. Restart Windows too' })"; exit 1 }
if ($needRestart) { Say 'done. Restart Windows now.' }
else { Say 'done. A restart may be needed for new drivers.' }
