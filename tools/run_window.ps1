# 12-23: build, then one gameplay boot (no title pre-check: diagnostic only, nothing the GPU executes changes)
# with KYTY_DIAG_WINDOW=1: are the written buffers with a GPU-made V# already resident / marked before binding?
param([string]$Name = 'window1')
$tools = 'C:\Dev\kyty_tools'
$sw    = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on'
& "$tools\build_main.ps1" *> $null
if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
$env:KYTY_DIAG_WINDOW = '1'
try {
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 40 -Switches $sw -LimitSeconds 1500
    ($out | Select-String -Pattern "^${Name}_game game:|fatal:|TIME LIMIT").Line
} finally { $env:KYTY_DIAG_WINDOW = $null }
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_${Name}_full.txt" -Force
python "$tools\window_sum.py" "$tools\bench_log_${Name}_full.txt"
& "$tools\gpuclock\gpuclock.exe" get
