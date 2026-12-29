param($out, $hv)
while ($true) {
    $t = Get-Date -Format 'HH:mm:ss'
    $lines = @("== $t")
    try {
        $s = (Get-Counter '\GPU Engine(*)\Utilization Percentage' -ErrorAction Stop).CounterSamples |
            Where-Object { $_.CookedValue -gt 0.5 }
        foreach ($x in $s) {
            if ($x.InstanceName -match 'pid_(\d+)_luid_(0x[0-9a-f]+_0x[0-9a-f]+).*engtype_(\w+)') {
                $p = (Get-Process -Id $matches[1] -ErrorAction SilentlyContinue).ProcessName
                $lines += ('{0,-20} pid {1,-6} luid {2} {3,-10} {4,5:N1} %' -f $p, $matches[1], $matches[2], $matches[3], $x.CookedValue)
            }
        }
    } catch { $lines += "counter failed: $_" }
    $cpu = (Get-Counter '\Processor(_Total)\% Processor Time').CounterSamples[0].CookedValue
    $lines += ('CPU total {0:N0} %' -f $cpu)
    Get-Process | Sort-Object CPU -Descending | Select-Object -First 5 | ForEach-Object { $lines += ('  {0,-20} cpu {1:N0} s' -f $_.ProcessName, $_.CPU) }
    $lines | Out-File -Encoding ascii $out
    & $hv text $out
    Start-Sleep -Seconds 10
}
