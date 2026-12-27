# 12-23: build, title check, then gameplay with the on/off rounds and a trace of the guarded prediction.
param([string]$Name = 'predict4', [switch]$Limit, [switch]$Crumbs)
$tools = 'C:\Dev\kyty_tools'
$sw    = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on'
& "$tools\build_main.ps1" *> $null
if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
if ($Limit) { $env:KYTY_DIAG_GUARD_LIMIT = '1' }
if ($Crumbs) { $env:KYTY_BREADCRUMBS = '1' }
try {
    "== title"
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_title" -Seconds 40 -Switches $sw -LimitSeconds 480
    ($out | Select-String -Pattern "^${Name}_title title:|fatal:|TIME LIMIT").Line
    $fatal = ($out | Select-String -Pattern 'fatal: (\d+)').Matches | ForEach-Object { [int]$_.Groups[1].Value } | Select-Object -Last 1
    (Select-String -Path C:\Dev\kyty_play.txt -Pattern 'guarded prediction 2s' | Select-Object -Last 1).Line
    if ($fatal -ne 0 -or ($out | Select-String -Pattern 'TIME LIMIT')) { 'title not clean: stopping'; exit 2 }
    "== gameplay"
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 4 -After "$tools\ab_after_predict.ps1" -Switches $sw -LimitSeconds 1500
    ($out | Select-String -Pattern "^${Name}_game game:|fatal:|TIME LIMIT").Line
} finally {
    $env:KYTY_DIAG_GUARD_LIMIT = $null
    $env:KYTY_BREADCRUMBS = $null
    Remove-Item C:\Dev\kyty_trace_sync_on, C:\Dev\kyty_predict_off -ErrorAction SilentlyContinue
}
$full = "$tools\bench_log_predict_ab_full.txt"
(Select-String -Path $full -Pattern 'ABSURD|^\[predict\] shader.*(predicted from|stays|waits again)|breadcrumbs|^\[diag\]   #').Line | Select-Object -First 60 | ForEach-Object { $_.Substring(0, [Math]::Min(230, $_.Length)) }
(Select-String -Path $full -Pattern 'guarded prediction 2s' | Select-Object -Last 3).Line
"error lines: " + (Select-String -Path $full -Pattern 'Fatal Error|Error ---|DeviceLost').Count
python "$tools\absplit_ops.py" "$tools\bench_log_predict_ab.txt" "$tools\ab_marks_predict.txt"
python "$tools\perop_log.py" $full 20
python "$tools\sync_sim.py" "$tools\trace_sync_predict_on.txt" | Select-Object -First 13
& "$tools\gpuclock\gpuclock.exe" get
