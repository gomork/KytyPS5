# Watches a running test boot for the "game stops submitting" stall: the GPU heartbeat in C:\Dev\kyty_play.txt
# shows the same host tick count, all done and all queues empty, eight times in a row (~40 s) after at least 10000
# ticks. Then the busiest thread of the emulator is sampled (thread_sample.ps1: rip + stack words; thread_regs.ps1:
# registers, code bytes around rip, what the registers point at) into C:\Dev\kyty_tools\stall_<Tag>.txt and the
# emulator is stopped, so the boot script ends at once instead of at its time limit.
# Usage: start as a job next to the boot; it ends by itself after -MaxSeconds.
param([string]$Tag = 'stall', [int]$MaxSeconds = 1500)
$log   = 'C:\Dev\kyty_play.txt'
$tools = 'C:\Dev\kyty_tools'
$deadline = (Get-Date).AddSeconds($MaxSeconds)
Start-Sleep 60   # (the log of the boot before is still there at first)
while ((Get-Date) -lt $deadline) {
    Start-Sleep 15
    if (-not (Test-Path $log)) { continue }
    # (2) A deadlock of the pipeline: the same host ticks, all done, guest queues NOT empty, twelve heartbeats in a row.
    $held = @(Get-Content $log -Tail 900 -ErrorAction SilentlyContinue | Where-Object { $_ -match 'gpu heartbeat:.*queues: (.*); host ticks: (\d+) submitted, (\d+) done' } | Select-Object -Last 12)
    if ($held.Count -eq 12) {
        $same = $true; $first = ''
        foreach ($b in $held) {
            $null = $b -match 'queues: (.*); host ticks: (\d+) submitted, (\d+) done'
            $key = "$($Matches[1])|$($Matches[2])"
            if ($Matches[1] -eq 'all empty' -or $Matches[2] -ne $Matches[3] -or [int64]$Matches[2] -lt 10000) { $same = $false }
            if ($first -eq '') { $first = $key } elseif ($key -ne $first) { $same = $false }
        }
        $p = Get-Process kyty_emulator -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($same -and $p) {
            $out = "$tools\deadlock_$Tag.txt"
            "DEADLOCK at $(Get-Date -Format HH:mm:ss): $first, process $($p.Id)" | Out-File -Encoding utf8 $out
            & "$tools\sampler\dump.exe" $p.Id 'C:\Dev\KytyPS5\_Build\windows\install' 2>&1 | Out-File -Encoding utf8 -Append $out
            Copy-Item $log "$tools\bench_log_${Tag}_DEADLOCK_full.txt" -Force
            Stop-Process -Id $p.Id -Force
            "stall recorded: $out"
            break
        }
    }
    $beats = @(Get-Content $log -Tail 900 -ErrorAction SilentlyContinue | Where-Object { $_ -match 'gpu heartbeat:.*queues: (.*); host ticks: (\d+) submitted, (\d+) done' } | Select-Object -Last 8)
    if ($beats.Count -lt 8) { continue }
    $ticks = @(); $idle = $true
    foreach ($b in $beats) {
        $null = $b -match 'queues: (.*); host ticks: (\d+) submitted, (\d+) done'
        $ticks += [int64]$Matches[2]
        if ($Matches[1] -ne 'all empty' -or $Matches[2] -ne $Matches[3]) { $idle = $false }
    }
    if (-not $idle -or ($ticks | Select-Object -Unique).Count -ne 1 -or $ticks[0] -lt 10000) { continue }
    $p = Get-Process kyty_emulator -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $p) { break }
    $out = "$tools\stall_$Tag.txt"
    "STALL at $(Get-Date -Format HH:mm:ss): host ticks $($ticks[0]), process $($p.Id)" | Out-File -Encoding utf8 $out
    $before = @{}
    $p.Threads | ForEach-Object { $before[$_.Id] = $_.TotalProcessorTime.TotalMilliseconds }
    Start-Sleep -Milliseconds 1500
    $p.Refresh()
    $busy = $p.Threads | ForEach-Object { [pscustomobject]@{ Id = $_.Id; Ms = [int]($_.TotalProcessorTime.TotalMilliseconds - $before[$_.Id]) } } | Sort-Object Ms -Descending | Select-Object -First 4
    ($busy | ForEach-Object { "thread $($_.Id): $($_.Ms) ms of 1500" }) | Out-File -Encoding utf8 -Append $out
    foreach ($t in ($busy | Where-Object { $_.Ms -gt 300 })) {
        "--- thread $($t.Id)" | Out-File -Encoding utf8 -Append $out
        & "$tools\thread_sample.ps1" -ProcId $p.Id -ThreadId $t.Id -Samples 8 | Out-File -Encoding utf8 -Append $out
        & "$tools\thread_regs.ps1" -ProcId $p.Id -ThreadId $t.Id -Before 160 -After 160 | Out-File -Encoding utf8 -Append $out
    }
    Copy-Item $log "$tools\bench_log_${Tag}_STALL_full.txt" -Force
    Stop-Process -Id $p.Id -Force
    "stall recorded: $out"
    break
}
