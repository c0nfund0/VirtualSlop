# SPDX-License-Identifier: GPL-3.0-or-later
# Helper for hcs-6.cmd (docs/GPUP_PLAN.md C.11). Prints, one per line:
#   libs    the WSL library folders in WSL's order: the inbox lxss\lib,
#           then the packaged WSL lib folder with libdxcore.so (it wins)
#   nv      the NVIDIA driver store folder that holds libcuda.so.1.1
#   report  what was found where (for the log)
param([string]$what)
$ErrorActionPreference = 'SilentlyContinue'
$inbox = Join-Path $env:SystemRoot 'System32\lxss\lib'
function Packaged {
    $p = Join-Path $env:ProgramFiles 'WSL\lib'
    if (Test-Path (Join-Path $p 'libdxcore.so')) { return $p }
    Get-ChildItem (Join-Path $env:ProgramFiles 'WindowsApps\MicrosoftCorporationII.WindowsSubsystemForLinux_*\lib') -Directory |
        Where-Object { Test-Path (Join-Path $_.FullName 'libdxcore.so') } |
        Select-Object -Last 1 -ExpandProperty FullName
}
function NvStore {
    $v = Get-CimInstance Win32_VideoController | Where-Object { $_.Name -like '*NVIDIA*' } | Select-Object -First 1
    $dirs = $v.InstalledDisplayDrivers -split ',' | ForEach-Object { Split-Path $_ } | Sort-Object -Unique
    $d = $dirs | Where-Object { Test-Path (Join-Path $_ 'libcuda.so.1.1') } | Select-Object -First 1
    if (-not $d) {
        $d = (Get-ChildItem (Join-Path $env:SystemRoot 'System32\DriverStore\FileRepository\*\libcuda.so.1.1') |
              Sort-Object LastWriteTime | Select-Object -Last 1).Directory.FullName
    }
    $d
}
switch ($what) {
    'libs' { if (Test-Path $inbox) { $inbox }; $p = Packaged; if ($p) { $p } }
    'nv'   { NvStore }
    default {
        foreach ($d in @($inbox, (Join-Path $env:ProgramFiles 'WSL\lib'), (Packaged))) {
            if ($d -and (Test-Path $d)) {
                "folder $d"
                Get-ChildItem $d -File | ForEach-Object { '  ' + $_.Name + '  ' + $_.Length }
            }
        }
        'libdxcore.so found in:'
        Get-ChildItem (Join-Path $env:ProgramFiles 'WSL'), (Join-Path $env:SystemRoot 'System32\lxss') -Recurse -Filter libdxcore.so |
            ForEach-Object { '  ' + $_.FullName }
        'NVIDIA driver store: ' + (NvStore)
    }
}
