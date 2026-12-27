# Thread split: builds the main tree, then runs the give-way A/B (ab_after46.ps1) in gameplay up to $Boots times
# and stops at the first boot whose log holds a "[stall]" report or an error. Logs: bench_log_hunt_<n>.txt.
param([int]$Boots = 3, [string]$Tag = 'hunt', [string]$After = 'C:\Dev\kyty_tools\ab_after46.ps1', [switch]$NoBuild, [string]$StopFile = '')
Remove-Item C:\Dev\kyty_tools\hunt_enough.txt, C:\Dev\kyty_tools\hunt_variant_runs.txt -ErrorAction SilentlyContinue
if (-not $NoBuild) {
    & C:\Dev\kyty_tools\build_main.ps1
    if ($LASTEXITCODE -ne 0) { "BUILD FAILED - no boot"; exit 1 }
    Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "C:\Dev\kyty_tools\exe\$Tag.exe" -Force
}
$start = 'C:\Dev\kyty_threadsplit_on', 'C:\Dev\kyty_threadsplit_streams', 'C:\Dev\kyty_threadsplit_reserve'
$run   = 'C:\Dev\kyty_threadsplit_packets', 'C:\Dev\kyty_threadsplit_overlap', 'C:\Dev\kyty_threadsplit_pause', 'C:\Dev\kyty_threadsplit_pause_dl', 'C:\Dev\kyty_threadsplit_pause_walk', 'C:\Dev\kyty_threadsplit_prio'
try {
    for ($n = 1; $n -le $Boots; $n++) {
        foreach ($f in $start) { New-Item -ItemType File -Path $f -Force | Out-Null }
        & C:\Dev\kyty_tools\bench_exe.ps1 -Exe "C:\Dev\kyty_tools\exe\$Tag.exe" -Tag "${Tag}_$n" -Game -Seconds 20 -After $After
        Copy-Item C:\Dev\kyty_tools\bench_log_splitprio.txt "C:\Dev\kyty_tools\bench_log_hunt_$n.txt" -Force
        Copy-Item C:\Dev\kyty_tools\ab_marks_split.txt "C:\Dev\kyty_tools\ab_marks_hunt_$n.txt" -Force
        $stall = Select-String -Path "C:\Dev\kyty_tools\bench_log_hunt_$n.txt" -Pattern '^\[stall\]' -Quiet
        $error1 = Select-String -Path "C:\Dev\kyty_tools\bench_log_hunt_$n.txt" -Pattern '--- (Fatal )?Error ---' -Quiet
        $log = Get-Content "C:\Dev\kyty_tools\bench_log_hunt_$n.txt"
        $absurd = @($log | Select-String -Pattern 'ABSURD|SKIPPED absurd|STALE CPU READ|absurd indirect').Count
        $held = 0; foreach ($l in $log) { $m = [regex]::Match($l, '(\d+) early labels held back'); if ($m.Success) { $held += [int]$m.Groups[1].Value } }
        $rows = @($log | Select-String -Pattern 'rows \(\d+ bytes of \d+\), (\d+) used' | Select-Object -Last 1 | ForEach-Object { $_.Matches[0].Groups[1].Value })
        $dw = 0; foreach ($l in $log) { $m = [regex]::Match($l, "(\d+)x the walker's dwords copied on the GPU"); if ($m.Success) { $dw += [int]$m.Groups[1].Value } }
        $crumbs = @($log | Select-String -Pattern 'breadcrumbs: on').Count
        $over = 0; foreach ($l in $log) { $m = [regex]::Match($l, '(\d+) older operations overtook'); if ($m.Success) { $over += [int]$m.Groups[1].Value } }
        "boot ${n}: stall report $stall, error $error1, absurd/stale lines $absurd, early labels held back $held, conflicts from the walker's GPU dword copy $dw, breadcrumbs on $crumbs, operations that overtook a waiting one $over, table rows $rows"
        if ($stall -or $error1) { break }
        if ($StopFile -ne '' -and (Test-Path $StopFile)) { "stop file present: enough runs"; break }
    }
} finally {
    Remove-Item ($start + $run) -ErrorAction SilentlyContinue
    & C:\Dev\kyty_tools\gpuclock\gpuclock.exe get
}
