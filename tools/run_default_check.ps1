# 12-24: the staged pipeline + chain dispatches side by side are the DEFAULT (opt-out: files
# C:\Dev\kyty_pipeline_off / kyty_recordthread_off / kyty_resolve_off / kyty_chainpar_off). Build, then:
#  1 title, everything opted out (expect no [record] / [pipeline] lines)
#  2 title, no files (expect them)
#  3 gameplay, no files, the chainpar opt-out toggled A B B A (ab_after_default.ps1)
#  4 gameplay, no files, 60 s
param([string]$Name = 'dflt', [switch]$NoBuild)
$tools = 'C:\Dev\kyty_tools'
$off   = 'C:\Dev\kyty_pipeline_off', 'C:\Dev\kyty_recordthread_off', 'C:\Dev\kyty_resolve_off', 'C:\Dev\kyty_chainpar_off'
$old   = 'kyty_rtbuf_on', 'kyty_rtbufw_on', 'kyty_window_nowait_on', 'kyty_chainpar_on', 'kyty_rtbuf_pause' | ForEach-Object { "C:\Dev\$_" }
if (-not $NoBuild) {
    & "$tools\build_main.ps1" *> $null
    if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
}
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
Remove-Item ($off + $old) -ErrorAction SilentlyContinue
$env:KYTY_BREADCRUMBS = '1'
$pick = 'game:|title:|record lines|fatal:|TIME LIMIT|stall recorded|emulator exited'
function Lines($full, $pattern, $n) {
    (Select-String -Path $full -Pattern $pattern | Select-Object -Last $n).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(330, $_.Length)) }
}
try {
    "== $(Get-Date -Format HH:mm) 1 title, opted out"
    'C:\Dev\kyty_pipeline_off', 'C:\Dev\kyty_recordthread_off' | ForEach-Object { New-Item -ItemType File -Path $_ -Force | Out-Null }
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_off_title" -Seconds 40 -Off -LimitSeconds 600
    ($out | Select-String -Pattern $pick).Line
    Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_${Name}_off_title_full.txt" -Force
    Lines "$tools\bench_log_${Name}_off_title_full.txt" 'compute batches 2s' 1
    Remove-Item $off -ErrorAction SilentlyContinue

    "== $(Get-Date -Format HH:mm) 2 title, default"
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_title" -Seconds 60 -Off -LimitSeconds 600
    ($out | Select-String -Pattern $pick).Line
    Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_${Name}_title_full.txt" -Force
    Lines "$tools\bench_log_${Name}_title_full.txt" 'ErrorDeviceLost|^\[pipeline\]|^\[record\]' 4
    Lines "$tools\bench_log_${Name}_title_full.txt" 'compute batches 2s' 1

    "== $(Get-Date -Format HH:mm) 3 gameplay, default, opt-out A B B A"
    Remove-Item "$tools\bench_log_default_ab_full.txt" -ErrorAction SilentlyContinue
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}ab_game" -Game -Seconds 30 -Off -After "$tools\ab_after_default.ps1" -LimitSeconds 1500
    ($out | Select-String -Pattern $pick).Line
    Remove-Item $off -ErrorAction SilentlyContinue
    $full = "$tools\bench_log_default_ab_full.txt"
    if (Test-Path $full) {
        Copy-Item $full "$tools\bench_log_${Name}ab_full.txt" -Force
        Lines $full 'ErrorDeviceLost|OUT OF ORDER' 4
        python "$tools\absplit_ops.py" $full "$tools\ab_marks_default.txt" | Select-Object -First 18
    } else { 'NO A/B LOG (the boot did not reach the measurement)' }

    "== $(Get-Date -Format HH:mm) 4 gameplay, default, 60 s"
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}b_game" -Game -Seconds 60 -Off -LimitSeconds 1200
    ($out | Select-String -Pattern $pick).Line
    $full = "$tools\bench_log_${Name}b_game_full.txt"
    Copy-Item C:\Dev\kyty_play.txt $full -Force
    Lines $full 'ErrorDeviceLost|OUT OF ORDER' 4
    Lines $full 'compute batches 2s' 1
    python "$tools\perop_log.py" $full 12 | Select-Object -First 1
} finally {
    $env:KYTY_BREADCRUMBS = $null
    Remove-Item ($off + $old) -ErrorAction SilentlyContinue
}
"== $(Get-Date -Format HH:mm) done"
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off)$' } | ForEach-Object { "LEFTOVER $($_.Name)" }
Get-ChildItem $tools -Filter "stall_${Name}*" | ForEach-Object { "STALL FILE $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
