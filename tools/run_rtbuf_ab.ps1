# 12-23: two gameplay boots of one binary, run-time buffers off (file C:\Dev\kyty_rtbuf_off from the start) and on,
# 70 s each; per-operation numbers of the last 25 windows.
param([string]$Exe = 'C:\Dev\kyty_tools\exe\rtbuf4.exe')
$tools = 'C:\Dev\kyty_tools'
& "$tools\build_main.ps1" *> $null
if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 12 | ForEach-Object { $_.Line }; exit 1 }
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe $Exe -Force
$sw    = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on'
foreach ($state in 'off', 'on') {
    if ($state -eq 'on') { New-Item -ItemType File -Path C:\Dev\kyty_rtbuf_on -Force | Out-Null } else { Remove-Item C:\Dev\kyty_rtbuf_on -ErrorAction SilentlyContinue }
    try { $out = & "$tools\rec_boot.ps1" -Exe $Exe -Tag "rtab_$state" -Game -Seconds 70 -Switches $sw -LimitSeconds 1500 }
    finally { Remove-Item C:\Dev\kyty_rtbuf_on -ErrorAction SilentlyContinue }
    ($out | Select-String -Pattern "^rtab_$state game:|fatal:|TIME LIMIT").Line
    python "$tools\perop_log.py" "$tools\bench_log_rtab_$state.txt" 25
    (Select-String -Path "$tools\bench_log_rtab_$state.txt" -Pattern 'call table at .*: \d+ rows .*, (\d+) used, (\d+) distinct' | Select-Object -Last 1).Line
}
& "$tools\gpuclock\gpuclock.exe" get
