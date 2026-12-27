# Same-session A/B: the flag file switches the feature (Mode 'off' = file present turns it off,
# Mode 'on' = file present turns it on). Per round: fps, GPU engine utilisation of the emulator
# (3D and compute, from Windows counters), emulator CPU, and the last diag lines.
param([string]$Flag, [string]$Label, [string]$FlagMeans = 'off', [int]$Rounds = 3)
$log = 'C:\Dev\kyty_play.txt'
$p = Get-Process kyty_emulator | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
$cores = [Environment]::ProcessorCount
function Read-Fps { [int][regex]::Match((Get-Process -Id $p.Id).MainWindowTitle, 'fps: (\d+)').Groups[1].Value }
function Read-GpuRaw {
    $all = Get-CimInstance Win32_PerfRawData_GPUPerformanceCounters_GPUEngine | Where-Object { $_.Name -like "pid_$($p.Id)_*" }
    $h = @{}; foreach ($x in $all) { $h[$x.Name] = $x }; $h
}
function Read-Gpu {
    # Busy share from two raw readings (RunningTime and the timestamp are in 100 ns); a single
    # formatted reading returns 0, and Get-Counter paths are localized on this Windows.
    $a = Read-GpuRaw; Start-Sleep 1; $b = Read-GpuRaw
    $d3 = 0.0; $cp = 0.0
    foreach ($name in $b.Keys) {
        if (-not $a.ContainsKey($name)) { continue }
        $dt = [double]($b[$name].Timestamp_Sys100NS - $a[$name].Timestamp_Sys100NS)
        if ($dt -le 0) { continue }
        $u = ($b[$name].RunningTime - $a[$name].RunningTime) / $dt * 100
        if ($name -like '*engtype_3D') { $d3 += $u } elseif ($name -like '*engtype_Compute*') { $cp += $u }
    }
    [pscustomobject]@{ D3 = $d3; Compute = $cp }
}
$results = @()
foreach ($round in 1..$Rounds) {
    foreach ($mode in @('on', 'off')) {
        $present = ($mode -eq $FlagMeans)
        if ($present) { New-Item -ItemType File $Flag -Force | Out-Null } else { Remove-Item $Flag -ErrorAction SilentlyContinue }
        Start-Sleep 15
        $start = (Get-Content $log | Measure-Object -Line).Lines
        $cpu0 = (Get-Process -Id $p.Id).TotalProcessorTime.TotalMilliseconds; $t0 = Get-Date
        $fps = @(); $d3 = @(); $cp = @()
        foreach ($i in 1..6) { $g = Read-Gpu; $d3 += $g.D3; $cp += $g.Compute; Start-Sleep 4; $fps += Read-Fps }
        $cpu = ((Get-Process -Id $p.Id).TotalProcessorTime.TotalMilliseconds - $cpu0) / ((Get-Date) - $t0).TotalMilliseconds / $cores * 100
        $new = Get-Content $log | Select-Object -Skip $start
        $diag = (($new | Select-String 'frame breakdown 2s' | Select-Object -Last 1).Line + ' || ' +
                 ($new | Select-String 'buffer sync 2s' | Select-Object -Last 1).Line + ' || ' +
                 ($new | Select-String 'sync downloads 2s' | Select-Object -Last 1).Line + ' || ' +
                 ($new | Select-String 'gpu compute time' | Select-Object -Last 1).Line + ' || ' +
                 ($new | Select-String 'walker check 2s' | Select-Object -Last 1).Line + ' || ' +
                 ($new | Select-String 'fault latency 2s' | Select-Object -Last 1).Line + ' || ' +
                 (($new | Select-String 'flush causes 2s' | Select-Object -Last 1) -join ' // ')) -replace '\[diag\] ', ''
        $results += "round $round $Label ${mode}: fps {0:N1} ({1}) | GPU 3D {2:N0}% compute {3:N0}% | CPU {4:N0}% of all cores | {5}" -f `
            (($fps | Measure-Object -Average).Average), ($fps -join ','), (($d3 | Measure-Object -Average).Average),
            (($cp | Measure-Object -Average).Average), $cpu, $diag
    }
}
Remove-Item $Flag -ErrorAction SilentlyContinue
$results
