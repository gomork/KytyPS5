# 12-23: build, title check, then gameplay: 30 s for the prediction sites to be learned, a 44 s trace, per-operation
# numbers. The guarded prediction is on with the pipeline (off file: C:\Dev\kyty_predict_off).
param([string]$Name = 'predict1')
$tools = 'C:\Dev\kyty_tools'
$sw    = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on'
& "$tools\build_main.ps1" *> $null
if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
"== title"
$out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_title" -Seconds 40 -Switches $sw -LimitSeconds 900
($out | Select-String -Pattern "^${Name}_title title:|fatal:|TIME LIMIT").Line
$fatal = ($out | Select-String -Pattern 'fatal: (\d+)').Matches | ForEach-Object { [int]$_.Groups[1].Value } | Select-Object -Last 1
(Select-String -Path C:\Dev\kyty_play.txt -Pattern '^\[predict\]').Line | Select-Object -First 14
(Select-String -Path C:\Dev\kyty_play.txt -Pattern 'guarded prediction 2s' | Select-Object -Last 2).Line
if ($fatal -ne 0 -or ($out | Select-String -Pattern 'TIME LIMIT')) { 'title not clean: stopping'; exit 2 }
"== gameplay"
$out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 30 -After "$tools\ab_after_synctrace.ps1" -Switches $sw -LimitSeconds 1500
($out | Select-String -Pattern "^${Name}_game game:|fatal:|TIME LIMIT").Line
Remove-Item C:\Dev\kyty_trace_sync_on -ErrorAction SilentlyContinue
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_${Name}_full.txt" -Force
Copy-Item C:\Dev\kyty_trace_sync.txt "$tools\trace_sync_$Name.txt" -Force
(Select-String -Path "$tools\bench_log_${Name}_full.txt" -Pattern '^\[predict\]').Line | Select-Object -First 24
(Select-String -Path "$tools\bench_log_${Name}_full.txt" -Pattern 'guarded prediction 2s' | Select-Object -Last 3).Line
"error lines: " + (Select-String -Path "$tools\bench_log_${Name}_full.txt" -Pattern 'Fatal Error|Error ---|DeviceLost').Count
python "$tools\perop_log.py" "$tools\bench_log_${Name}_full.txt" 20
python "$tools\sync_sim.py" "$tools\trace_sync_$Name.txt" | Select-Object -First 13
& "$tools\gpuclock\gpuclock.exe" get
