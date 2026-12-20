# SPDX-License-Identifier: GPL-3.0-or-later
<#
.SYNOPSIS
  The -hyperv bench experiment (docs/HYPERV_ENLIGHTENMENTS.md "Bench
  experiment"): a Windows guest with and without Hyper-V enlightenments.

.DESCRIPTION
  On the host (default): starts vslop.exe with the VM's vm.cfg once per mode
  (-hyperv off, -hyperv on, or the lists given), and for each run measures
    - the time from start until the guest agent connects (the guest's
      services are up: the vslop-agent service must be installed in it),
    - vslop.exe's CPU time over -IdleSeconds once the guest has settled
      (-SettleSeconds after the agent), as a percentage of one core,
    - what vslop said it gave the guest (its "Hyper-V enlightenments:" and
      "left out" lines),
  then presses the power button and waits for vslop to end. One line per
  run, to paste into docs/BENCH_REPORTS.md, is printed and appended to
  -Out.

  In the guest (-Guest): one line with HypervisorPresent, systeminfo's
  Hyper-V lines, the performance counter's frequency (10 MHz = the
  hypervisor's reference time), the timer resolution (NtQueryTimerResolution)
  and the guest's own CPU load over 30 s. Run it in the Windows guest during
  a host run's settle time, once per mode, and paste its line next to the
  host's.

  The control port token is made here for each run and never printed.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File tools\hyperv_bench.ps1 -Vslop build\vslop.exe -Config "$env:USERPROFILE\vslop VMs\Win11\vm.cfg"
.EXAMPLE
  powershell -ExecutionPolicy Bypass -File tools\hyperv_bench.ps1 -Config ...\vm.cfg -Modes off,on,"relaxed,vpindex,time,synic,stimer,frequencies" -Runs 2
.EXAMPLE
  (in the guest) powershell -ExecutionPolicy Bypass -File hyperv_bench.ps1 -Guest -Label on
#>
param(
    [switch]$Guest,
    [string]$Label = "",
    [string]$Vslop = "build\vslop.exe",
    [string]$Config = "",
    [string[]]$Modes = @("off", "on"),
    [int]$Runs = 1,
    [int]$Port = 5598,
    [int]$BootTimeout = 900,
    [int]$SettleSeconds = 120,
    [int]$IdleSeconds = 60,
    [string]$Out = "hyperv_bench.txt"
)
$ErrorActionPreference = "Stop"

# ------------------------------------------------------------ the guest
if ($Guest) {
    Add-Type -Namespace VslopBench -Name Nt -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("ntdll.dll")]
public static extern int NtQueryTimerResolution(out uint min, out uint max, out uint cur);
'@
    $cs = Get-CimInstance Win32_ComputerSystem
    $hv = ((systeminfo) -join "`n") -split "`n" | Where-Object { $_ -match "Hyper-V|hypervisor" } |
          ForEach-Object { $_.Trim() }
    [uint32]$mn = 0; [uint32]$mx = 0; [uint32]$cur = 0
    [void][VslopBench.Nt]::NtQueryTimerResolution([ref]$mn, [ref]$mx, [ref]$cur)
    $qpc = [System.Diagnostics.Stopwatch]::Frequency
    $load = (Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 1 -MaxSamples 30).CounterSamples |
            Measure-Object -Property CookedValue -Average
    $up = (Get-Date) - (Get-CimInstance Win32_OperatingSystem).LastBootUpTime
    $line = "| guest | {0} | HypervisorPresent {1} | QPC {2} Hz | timer res min/max/now {3:N3}/{4:N3}/{5:N3} ms | guest CPU {6:N1}% (30 s) | up {7:N0} s | systeminfo: {8} |" -f `
        $Label, $cs.HypervisorPresent, $qpc, ($mx / 10000.0), ($mn / 10000.0), ($cur / 10000.0), $load.Average,
        $up.TotalSeconds, ($hv -join "; ")
    Write-Output $line
    exit 0
}

# ------------------------------------------------------------- the host
if (-not $Config) { throw "-Config VM.CFG is needed (the Windows guest's vm.cfg)" }
if (-not (Test-Path $Vslop)) { throw "no vslop.exe at $Vslop" }
if (-not (Test-Path $Config)) { throw "no vm.cfg at $Config" }

# One command on the control port: the reply's text (OK/ERR line, or a DATA block's bytes).
function Invoke-Ctl([string]$Token, [string]$Command) {
    $c = New-Object System.Net.Sockets.TcpClient
    try {
        $c.Connect("127.0.0.1", $Port)
        $s = $c.GetStream()
        $s.ReadTimeout = 15000
        $enc = New-Object System.Text.UTF8Encoding($false)
        function ReadLine() {
            $b = New-Object System.Collections.Generic.List[byte]
            while ($true) {
                $x = $s.ReadByte()
                if ($x -lt 0) { break }
                if ($x -eq 10) { break }
                if ($x -ne 13) { $b.Add([byte]$x) }
            }
            return $enc.GetString($b.ToArray())
        }
        $w = $enc.GetBytes("$Token`n$Command`n")
        $s.Write($w, 0, $w.Length)
        $hello = ReadLine
        if (-not $hello.StartsWith("OK")) { return "ERR login" }
        $head = ReadLine
        if ($head.StartsWith("DATA ")) {
            $n = [int]($head.Split(" ")[1])
            $buf = New-Object byte[] $n
            $got = 0
            while ($got -lt $n) { $k = $s.Read($buf, $got, $n - $got); if ($k -le 0) { break }; $got += $k }
            return $enc.GetString($buf, 0, $got)
        }
        return $head
    } catch {
        return "ERR $($_.Exception.Message)"
    } finally {
        $c.Close()
    }
}

function New-Token {
    $b = New-Object byte[] 18
    [System.Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($b)
    return ([Convert]::ToBase64String($b) -replace "[+/=]", "x")
}

$version = (& $Vslop -version 2>$null | Select-Object -First 1)
$ncpu = [Environment]::ProcessorCount
foreach ($mode in $Modes) {
    for ($run = 1; $run -le $Runs; $run++) {
        $tok = New-Token
        $err = [System.IO.Path]::GetTempFileName()
        $outf = [System.IO.Path]::GetTempFileName()
        $vargs = @("-config", "`"$Config`"", "-hyperv", $mode, "-control", "127.0.0.1:$Port,token=$tok")
        Write-Host "run $run, -hyperv $mode ..."
        $t0 = Get-Date
        $p = Start-Process -FilePath $Vslop -ArgumentList $vargs -PassThru -RedirectStandardError $err -RedirectStandardOutput $outf
        $boot = $null
        while (((Get-Date) - $t0).TotalSeconds -lt $BootTimeout -and -not $p.HasExited) {
            Start-Sleep -Milliseconds 500
            $a = Invoke-Ctl $tok "agent"
            if ($a -match "guest agent connected") { $boot = ((Get-Date) - $t0).TotalSeconds; break }
        }
        $cpu = $null
        if ($null -ne $boot -and -not $p.HasExited) {
            Write-Host ("  agent after {0:N1} s; settling {1} s, then measuring {2} s (run -Guest in the guest now)" -f $boot, $SettleSeconds, $IdleSeconds)
            Start-Sleep -Seconds $SettleSeconds
            $p.Refresh(); $c0 = $p.TotalProcessorTime.TotalSeconds; $w0 = Get-Date
            Start-Sleep -Seconds $IdleSeconds
            $p.Refresh(); $c1 = $p.TotalProcessorTime.TotalSeconds; $w1 = Get-Date
            $cpu = 100.0 * ($c1 - $c0) / ($w1 - $w0).TotalSeconds
        }
        if (-not $p.HasExited) {
            [void](Invoke-Ctl $tok "shutdown")
            if (-not $p.WaitForExit(180000)) { [void](Invoke-Ctl $tok "poweroff"); [void]$p.WaitForExit(30000) }
        }
        $log = (Get-Content $err -ErrorAction SilentlyContinue) + (Get-Content $outf -ErrorAction SilentlyContinue)
        Remove-Item $err, $outf -ErrorAction SilentlyContinue
        $gave = ($log | Select-String "Hyper-V enlightenments:" | Select-Object -First 1)
        $left = ($log | Select-String "-hyperv:" | Select-Object -First 1)
        $line = "| {0:yyyy-MM-dd HH:mm} | {1} | -hyperv {2} | run {3} | {4} | {5} | boot to agent {6} | vslop.exe idle CPU {7} of one core ({8} s, {9} host CPUs) |" -f `
            (Get-Date), $version, $mode, $run,
            $(if ($gave) { $gave.Line.Trim() } else { "no enlightenments line" }),
            $(if ($left) { $left.Line.Trim() } else { "nothing left out/refused" }),
            $(if ($null -ne $boot) { "{0:N1} s" -f $boot } else { "n/a (no agent within $BootTimeout s, or vslop ended: exit $($p.ExitCode))" }),
            $(if ($null -ne $cpu) { "{0:N1}%" -f $cpu } else { "n/a" }),
            $IdleSeconds, $ncpu
        Write-Output $line
        Add-Content -Path $Out -Value $line
    }
}
