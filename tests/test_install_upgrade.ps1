# SPDX-License-Identifier: GPL-3.0-or-later
# install.ps1 replaces programs that are still running: its own functions,
# taken out of the script, on files in a new folder. Run by
# tests/test_agent_svc.sh where pwsh is installed, or on Windows:
#   powershell -ExecutionPolicy Bypass -File test_install_upgrade.ps1 install.ps1
# On Windows the old program really runs (a copy of cmd.exe) and the locked
# file is really open. Linux deletes and overwrites running programs, so there
# Windows' rules for the two are put in front of the real Copy-, Move- and
# Remove-Item. Services and processes are always made up: this never stops the
# agent of the machine it runs on.
param([Parameter(Mandatory = $true)][string]$Script)
$ErrorActionPreference = 'Stop'      # as install.ps1
$win = $env:OS -eq 'Windows_NT'
$script:checks = 0; $script:bad = 0
function Check($ok, $what) { $script:checks++; if (-not $ok) { $script:bad++; Write-Host "FAIL: $what" } }

$errs = $null; $tok = $null
$ast = [Management.Automation.Language.Parser]::ParseFile((Resolve-Path $Script).Path, [ref]$tok, [ref]$errs)
Check (-not $errs) 'install.ps1 parses'
# No program may be copied straight over the installed one outside the functions
$raw = @($ast.FindAll({ param($n) $n -is [Management.Automation.Language.CommandAst] -and $n.GetCommandName() -eq 'Copy-Item' -and
    $n.Extent.Text -match '(\$exe|\$sdst)\s*$' }, $true))
foreach ($c in $raw) { Check $false "line $($c.Extent.StartLineNumber) copies over a program that may run: $($c.Extent.Text)" }
$want = 'Move-Retry', 'Remove-OldProgram', 'Set-RunningFile', 'Install-Program', 'Test-SameFile', 'Stop-ServiceFor', 'Stop-Agent',
    'Install-AgentProgram', 'Remove-AgentService', 'Start-AgentService'
foreach ($f in $want) {
    $d = $ast.Find({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq $f }, $true)
    Check $d "install.ps1 has $f"
    if ($d) { . ([ScriptBlock]::Create($d.Extent.Text)) }
}
if ($script:bad) { Write-Host "FAIL: install upgrade: $script:bad of $script:checks checks"; exit 1 }

# ---- what the functions see ----
$svcName = 'vslop-agent-svc'
function Say($m) { $script:said += "$m`n" }
function Get-Service { param($Name) $script:svc }
function Stop-Service { param($InputObject, [switch]$Force, [switch]$NoWait)
    if (-not $NoWait) { $script:endless = $true }      # the real one waits for a service that hangs
    $script:svc.Status = if ($script:svcStuck) { 'StopPending' } else { 'Stopped' }
}
function Start-Service { param($Name) $script:started = $true; if ($script:svc.Status -eq 'Stopped') { $script:svc.Status = 'Running' } }
function sc.exe { $script:sc += "$args;"; $global:LASTEXITCODE = 0; if ($script:svc.Status -eq 'Stopped') { $script:svc = $null } }
function Get-Process { param($Name) if ($script:agentRuns) { [pscustomobject]@{ Id = 4711 } } }
function Stop-Process { param([Parameter(ValueFromPipeline = $true)]$InputObject, [switch]$Force) process { if (-not $script:agentStuck) { $script:agentRuns = $false } } }
function Wait-Process { param([Parameter(ValueFromPipeline = $true)]$InputObject, $Timeout) process { } }
if (-not $win) {
    function Held($p, $re) { (Test-Path $p -PathType Leaf) -and [IO.File]::ReadAllText("$p") -match $re }
    function Start-Sleep { param($Milliseconds) }
    function Remove-Item {
        [CmdletBinding()] param([Parameter(ValueFromPipeline = $true, Position = 0)]$Path, [switch]$Force)
        process {
            if (Held $Path '^(RUNS|LOCKED)') { Write-Error "access to $Path is denied"; return }
            Microsoft.PowerShell.Management\Remove-Item -Path "$Path" -Force
        }
    }
    function Copy-Item {
        [CmdletBinding()] param([Parameter(Position = 0)]$Path, [Parameter(Position = 1)]$Destination, [switch]$Force)
        if (Held $Destination '^(RUNS|LOCKED)') { Write-Error "$Destination is used by another process"; return }
        Microsoft.PowerShell.Management\Copy-Item -Path $Path -Destination $Destination -Force
    }
    function Move-Item {
        [CmdletBinding()] param([Parameter(Position = 0)]$Path, [Parameter(Position = 1)]$Destination)
        if ((Held $Path '^LOCKED') -or ($Path -eq $script:noMove -and $script:noMoves-- -gt 0)) { Write-Error "$Path is used by another process"; return }
        Microsoft.PowerShell.Management\Move-Item -Path $Path -Destination $Destination
    }
}

$top = Join-Path ([IO.Path]::GetTempPath()) ('vslop-upgrade-' + [Guid]::NewGuid().ToString('N'))
$script:held = $null; $script:n = 0
# A folder with the disc's new program and an old one: none, idle, RUNS, LOCKED
function Setup($old) {
    $script:dir = Join-Path $top (++$script:n); New-Item -ItemType Directory $script:dir | Out-Null
    $script:src = Join-Path $script:dir 'disc.exe'; $script:exe = Join-Path $script:dir 'vslop-agent.exe'
    [IO.File]::WriteAllText($script:src, 'the new one')
    (Get-Item $script:src).IsReadOnly = $true      # as on a CD
    if ($old -eq 'RUNS' -and $win) {
        [IO.File]::Copy("$env:SystemRoot\System32\cmd.exe", $script:exe)
        $script:held = Start-Process $script:exe '/k' -PassThru -WindowStyle Hidden
        Start-Sleep -Seconds 1
        Check (-not $script:held.HasExited) 'the old program is running'
    } elseif ($old -ne 'none') { [IO.File]::WriteAllText($script:exe, "$old, the old one") }
    if ($old -eq 'LOCKED' -and $win) { $script:held = [IO.File]::Open($script:exe, 'Open', 'Read', 'Read') }
    $script:oldHash = if ($old -ne 'none') { (Get-FileHash $script:exe).Hash }
    $script:said = ''; $script:failed = 0; $script:needRestart = $false; $script:noMove = $null; $script:noMoves = 1000
    $script:endless = $false; $script:started = $false; $script:sc = ''
    $script:svc = $null; $script:svcStuck = $false; $script:agentRuns = $false; $script:agentStuck = $false
}
function RunningService {
    $s = New-Object psobject -Property @{ Status = 'Running' }
    $s | Add-Member ScriptMethod WaitForStatus { param($want, $time) if ($this.Status -ne $want) { throw 'time out' } } -PassThru
}
function Release {
    if ($script:held -is [IO.FileStream]) { $script:held.Close() } elseif ($script:held) { $script:held.Kill(); $script:held.WaitForExit() }
    $script:held = $null
}
function IsNew { [IO.File]::ReadAllText($script:exe) -eq 'the new one' }
function IsOld { (Get-FileHash $script:exe).Hash -eq $script:oldHash }
function Left($pattern) { @(Get-ChildItem -Path (Join-Path $script:dir $pattern)).Count }

try {
    Setup 'none'
    Check ((Install-AgentProgram $src $exe) -eq $true) 'first install'
    Check (IsNew) 'first install: the new program is there'
    Check (-not (Get-Item $exe).IsReadOnly) 'first install: no longer read-only'

    Setup 'idle'
    $script:svc = RunningService; $script:agentRuns = $true
    Check ((Install-AgentProgram $src $exe) -eq $true) 'agent that stops'
    Check ((IsNew) -and $failed -eq 0 -and -not $needRestart) 'agent that stops: replaced, no restart'
    Check ((Left '*.old-*') -eq 0 -and (Left '*.new') -eq 0) 'agent that stops: nothing left over'

    # the bug: the old agent does not end, its file is in use
    Setup 'RUNS'
    $script:svc = RunningService; $script:svcStuck = $true; $script:agentRuns = $true; $script:agentStuck = $true
    Check ((Install-AgentProgram $src $exe) -eq $true) 'agent still running: the install goes on'
    Check (IsNew) 'agent still running: the new program is in place'
    Check ($failed -eq 0 -and $needRestart) 'agent still running: no failure, restart asked for'
    Check ($said -match 'service did not stop' -and $said -match 'could not be stopped \(process 4711\)') 'agent still running: both are said'
    Check ((Left '*.old-*') -eq 1) 'agent still running: the old program is renamed'
    Release
    Get-ChildItem (Join-Path $dir '*.old-*') | ForEach-Object { if (-not $win) { [IO.File]::WriteAllText($_.FullName, 'ended') } }
    Check ((Install-Program $src $exe) -and (IsNew) -and (Left '*.old-*') -eq 0) 'installing the same again removes the renamed one'

    # what follows: the hanging service is kept for the restart, never waited for without end
    Setup 'none'; $script:svc = RunningService; $script:svcStuck = $true
    Check (-not (Stop-ServiceFor $svcName 1)) 'hanging service: said not to have stopped'
    Check ((Start-AgentService) -eq $true -and $needRestart -and -not $started -and $sc -eq '') 'hanging service: kept, a restart asked for'
    Check ((Remove-AgentService 'test') -eq $false -and $failed -eq 1) 'hanging service: removing it ends and is counted'
    Check (-not $endless) 'hanging service: never an endless wait'
    Setup 'none'; $script:svc = RunningService
    Check ((Stop-ServiceFor $svcName 1) -and (Start-AgentService) -eq $true -and $svc.Status -eq 'Running' -and -not $needRestart) 'service that stops: started again'
    Check ((Remove-AgentService 'test') -eq $true -and -not $svc) 'service that stops: removed'
    Setup 'idle'
    Check (-not (Test-SameFile $src $exe) -and (Test-SameFile $src $src) -and -not (Test-SameFile (Join-Path $dir 'gone') $exe)) 'same file, or not, or unreadable'

    # cannot even be renamed
    Setup 'LOCKED'
    Check ((Install-AgentProgram $src $exe) -eq $true) 'locked file: the install goes on with the old agent'
    Check ((IsOld) -and $failed -eq 1 -and $said -match 'stays in use') 'locked file: kept, counted and said'
    Check ((Left '*.new') -eq 0) 'locked file: no copy left over'
    Release

    if (-not $win) {
        Setup 'RUNS'; $script:noMove = "$exe.new"
        Check (-not (Install-Program $src $exe)) 'the new one cannot be moved in: said so'
        Check ((IsOld) -and (Left '*.old-*') -eq 0) 'the new one cannot be moved in: the old one is put back'
        Setup 'RUNS'; $script:noMove = "$exe.new"; $script:noMoves = 3
        Check ((Install-Program $src $exe) -and (IsNew)) 'the new one is held for a moment: tried again'
        Setup 'none'; [IO.File]::WriteAllText("$exe.old-1", 'all there is'); $script:noMove = "$exe.new"
        Check (-not (Install-Program $src $exe) -and (Left '*.old-*') -eq 1) 'no program but a renamed one: it is kept'
    }

    Setup 'none'; $script:src = Join-Path $dir 'gone.exe'
    Check ((Install-AgentProgram $src $exe) -eq $false) 'unreadable disc, no old agent: no agent'
    Check ($failed -eq 1 -and $said -match 'no guest agent installed') 'unreadable disc: counted and said'
    Setup 'idle'; $script:src = Join-Path $dir 'gone.exe'
    Check ((Install-AgentProgram $src $exe) -eq $true -and (IsOld) -and $failed -eq 1) 'unreadable disc: the old agent stays'
} finally {
    Release
    if ($script:dir) { Microsoft.PowerShell.Management\Remove-Item -Recurse -Force $top }
}
if ($script:bad) { Write-Host "FAIL: install upgrade: $script:bad of $script:checks checks"; exit 1 }
$how = if ($win) { 'a program really running' } else { "Windows' file rules imitated" }
Write-Host "PASS: install.ps1 upgrades a running agent ($how): $script:checks checks"
