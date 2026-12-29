# SPDX-License-Identifier: GPL-3.0-or-later
# vslop GPU-P: find dxgkrnl's watchdog log entries for the refused
# submissions in a live kernel dump. Writes only the bytes around them
# to wdlog-hits.txt next to this script; the dump stays where it is.
# Reads the newest dump in Task Manager's LiveKernelDumps folder unless
# -Dump is given. Read-only.
#
# dxgkrnl's submit size check, when it refuses, logs two numbers to the
# watchdog log (WdLogSingleEntry2): the private data size sent and the
# context's DmaBufferPrivateDataSize. The entries repeat, one per
# refused submission, with the same stride and neighbours.
param([string]$Dump = "", [int[]]$Sizes = @(852, 2452))
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
if (-not $Dump) {
  $dir = Join-Path $env:LOCALAPPDATA "Microsoft\Windows\TaskManager\LiveKernelDumps"
  $f = Get-ChildItem -Path $dir -Filter *.dmp -Recurse -ErrorAction SilentlyContinue | Sort-Object LastWriteTime -Descending | Select-Object -First 1
  if (-not $f) { Write-Host "No dump in $dir. Pass -Dump <file>."; exit 1 }
  $Dump = $f.FullName
}
$out = Join-Path $here "wdlog-hits.txt"
"dump: $(Split-Path -Leaf $Dump), $((Get-Item $Dump).Length) bytes, sizes: $($Sizes -join ', ')" | Set-Content $out
$want = @{}
foreach ($s in $Sizes) { $want[[uint64]$s] = 1 }
$fs = [System.IO.File]::OpenRead($Dump)
$chunk = 64MB
$buf = New-Object byte[] ($chunk + 256)
$pos = [int64]0
$hits = 0
while ($true) {
  $fs.Position = $pos
  $n = $fs.Read($buf, 0, $buf.Length)
  if ($n -le 136) { break }
  $lim = [Math]::Min($n - 72, $chunk)
  for ($i = 64; $i -lt $lim; $i += 8) {
    if ($buf[$i + 2] -ne 0 -or $buf[$i + 3] -ne 0 -or $buf[$i + 7] -ne 0) { continue }
    $v = [BitConverter]::ToUInt64($buf, $i)
    if (-not $want.ContainsKey($v)) { continue }
    $q = @()
    for ($k = -8; $k -le 8; $k++) { $q += ('{0:X16}' -f [BitConverter]::ToUInt64($buf, $i + 8 * $k)) }
    if (($q | Where-Object { $_ -like 'FFFF*' }).Count -eq 0) { continue }   # an entry holds a kernel code address
    "{0:X12} {1}" -f ($pos + $i), ($q -join ' ') | Add-Content $out
    $hits++
    if ($hits -ge 4000) { break }
  }
  if ($hits -ge 4000 -or $n -lt $buf.Length) { break }
  $pos += $chunk
}
$fs.Close()
"hits: $hits" | Add-Content $out
Write-Host "wrote $out ($hits hits)"
