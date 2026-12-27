# 12-23: by-address windows. Build, title check, then a gameplay boot, both with the run-time buffers on
# (kyty_rtbuf_on) and the written ones too (kyty_rtbufw_on), breadcrumbs on (a hang names its dispatch).
param([string]$Name = 'window2', [int]$Seconds = 40, [switch]$Trace)
$tools = 'C:\Dev\kyty_tools'
$sw    = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on', 'kyty_rtbuf_on', 'kyty_rtbufw_on'
& "$tools\build_main.ps1" *> $null
if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
$env:KYTY_BREADCRUMBS = '1'
try {
    "== title"
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_title" -Seconds 40 -Switches $sw -LimitSeconds 480
    ($out | Select-String -Pattern "^${Name}_title title:|fatal:|TIME LIMIT").Line
    Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_${Name}_title_full.txt" -Force
    (Select-String -Path C:\Dev\kyty_play.txt -Pattern '^\[rtbuf\]|breadcrumbs: recorded|^\[diag\]   #').Line | Select-Object -First 40 | ForEach-Object { $_.Substring(0, [Math]::Min(230, $_.Length)) }
    $fatal = ($out | Select-String -Pattern 'fatal: (\d+)').Matches | ForEach-Object { [int]$_.Groups[1].Value } | Select-Object -Last 1
    if ($fatal -ne 0 -or ($out | Select-String -Pattern 'TIME LIMIT')) { 'title not clean: stopping'; exit 2 }
    "== gameplay"
    if ($Trace) {
        $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds $Seconds -After "$tools\ab_after_synctrace.ps1" -Switches $sw -LimitSeconds 1500
    } else {
        $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds $Seconds -Switches $sw -LimitSeconds 1500
    }
    ($out | Select-String -Pattern "^${Name}_game game:|fatal:|TIME LIMIT").Line
} finally {
    $env:KYTY_BREADCRUMBS = $null
    Remove-Item C:\Dev\kyty_trace_sync_on -ErrorAction SilentlyContinue
}
$full = "$tools\bench_log_${Name}_full.txt"
Copy-Item C:\Dev\kyty_play.txt $full -Force
if ($Trace) { Copy-Item C:\Dev\kyty_trace_sync.txt "$tools\trace_sync_${Name}.txt" -Force }
(Select-String -Path $full -Pattern '^\[rtbuf\]|breadcrumbs: recorded|^\[diag\]   #').Line | Sort-Object -Unique | Select-Object -First 50 | ForEach-Object { $_.Substring(0, [Math]::Min(230, $_.Length)) }
"error lines: " + (Select-String -Path $full -Pattern 'Fatal Error|Error ---|DeviceLost').Count
python "$tools\perop_log.py" $full 20
if ($Trace) { python "$tools\sync_sim.py" "$tools\trace_sync_${Name}.txt" | Select-Object -First 13 }
& "$tools\gpuclock\gpuclock.exe" get
