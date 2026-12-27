# 12-23: build, title check with the no-wait census on, then gameplay A B B A + a trace with it on.
$tools = 'C:\Dev\kyty_tools'
$sw    = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on'
& "$tools\build_main.ps1" *> $null
if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 10 | ForEach-Object { $_.Line }; exit 1 }
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\nowait2.exe" -Force
"== title, no-wait census on"
New-Item -ItemType File -Path C:\Dev\kyty_splitnowait_on -Force | Out-Null
try {
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\nowait2.exe" -Tag nowait2_title -Seconds 40 -Switches $sw -LimitSeconds 900
} finally { Remove-Item C:\Dev\kyty_splitnowait_on -ErrorAction SilentlyContinue }
($out | Select-String -Pattern '^nowait2_title title:|fatal:|TIME LIMIT').Line
$fatal = ($out | Select-String -Pattern 'fatal: (\d+)').Matches | ForEach-Object { [int]$_.Groups[1].Value } | Select-Object -Last 1
(Select-String -Path C:\Dev\kyty_play.txt -Pattern 'split census no-wait 2s' | Select-Object -Last 2).Line
if ($fatal -ne 0) { 'title not clean: stopping'; exit 2 }
"== gameplay"
$out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\nowait2.exe" -Tag nowait2_game -Game -Seconds 4 -After "$tools\ab_after_nowait.ps1" -Switches $sw -LimitSeconds 1500
($out | Select-String -Pattern '^nowait2_game game:|fatal:|TIME LIMIT').Line
Remove-Item C:\Dev\kyty_splitnowait_on, C:\Dev\kyty_trace_sync_on -ErrorAction SilentlyContinue
python "$tools\absplit_ops.py" "$tools\bench_log_nowait_ab.txt" "$tools\ab_marks_nowait.txt"
(Select-String -Path "$tools\bench_log_nowait_ab_full.txt" -Pattern 'split census no-wait 2s' | Select-Object -Last 4).Line
python "$tools\sync_sim.py" "$tools\trace_sync_nowait_on.txt" | Select-Object -First 16
& "$tools\gpuclock\gpuclock.exe" get
