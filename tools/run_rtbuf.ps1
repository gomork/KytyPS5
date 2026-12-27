# 12-23: build, title check, then gameplay: 30 s to let the run-time buffer requests happen, a 44 s trace, and
# A B B A of the requests' effect is not possible (a learned request stays) - so: trace + per-operation numbers.
param([string]$Name = 'rtbuf1')
$tools = 'C:\Dev\kyty_tools'
$sw    = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on'
& "$tools\build_main.ps1" *> $null
if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 12 | ForEach-Object { $_.Line }; exit 1 }
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
"== title"
$out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_title" -Seconds 40 -Switches $sw -LimitSeconds 900
($out | Select-String -Pattern "^${Name}_title title:|fatal:|TIME LIMIT").Line
$fatal = ($out | Select-String -Pattern 'fatal: (\d+)').Matches | ForEach-Object { [int]$_.Groups[1].Value } | Select-Object -Last 1
(Select-String -Path C:\Dev\kyty_play.txt -Pattern '^\[rtbuf\]').Line | Select-Object -First 12
(Select-String -Path C:\Dev\kyty_play.txt -Pattern 'split census no-wait 2s' | Select-Object -Last 1).Line
if ($fatal -ne 0) { 'title not clean: stopping'; exit 2 }
"== gameplay"
$out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 30 -After "$tools\ab_after_synctrace.ps1" -Switches $sw -LimitSeconds 1500
($out | Select-String -Pattern "^${Name}_game game:|fatal:|TIME LIMIT").Line
Remove-Item C:\Dev\kyty_trace_sync_on -ErrorAction SilentlyContinue
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_${Name}_full.txt" -Force
Copy-Item C:\Dev\kyty_trace_sync.txt "$tools\trace_sync_$Name.txt" -Force
(Select-String -Path "$tools\bench_log_${Name}_full.txt" -Pattern '^\[rtbuf\]').Line | Select-Object -First 16
(Select-String -Path "$tools\bench_log_${Name}_full.txt" -Pattern 'Fatal Error|Error ---|DeviceLost').Count
python "$tools\sync_sim.py" "$tools\trace_sync_$Name.txt" | Select-Object -First 14
(Select-String -Path "$tools\bench_log_${Name}_full.txt" -Pattern 'walker waits by reader 2s' | Select-Object -Last 1).Line.Substring(0, 900)
& "$tools\gpuclock\gpuclock.exe" get
