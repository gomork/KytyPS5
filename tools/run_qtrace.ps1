# 12-25: one gameplay boot with the queue trace under the staged pipeline (ab_after_qtrace.ps1), then the two-thread
# replay (replay_pipeline.py). -Build builds first.
param([string]$Name = 'qt1', [switch]$Build)
$tools = 'C:\Dev\kyty_tools'
if ($Build) {
    & "$tools\build_main.ps1" *> $null
    if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
}
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | Remove-Item -ErrorAction SilentlyContinue
$env:KYTY_BREADCRUMBS = '1'
try {
    Remove-Item "$tools\trace_qtrace.txt", "$tools\bench_log_qtrace_full.txt" -ErrorAction SilentlyContinue
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 30 -Off -After "$tools\ab_after_qtrace.ps1" -LimitSeconds 1500
    ($out | Select-String -Pattern 'game:|record lines|fatal:|TIME LIMIT|stall recorded|emulator exited').Line
    $full = "$tools\bench_log_qtrace_full.txt"
    if (Test-Path $full) {
        Copy-Item $full "$tools\bench_log_${Name}_full.txt" -Force
        (Select-String -Path $full -Pattern 'ErrorDeviceLost|OUT OF ORDER|Fatal' | Select-Object -First 4).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(200, $_.Length)) }
        (Select-String -Path $full -Pattern 'frame breakdown 2s' | Select-Object -Last 12).Line
        Copy-Item "$tools\trace_qtrace.txt" "$tools\trace_${Name}.txt" -Force
        "trace: $((Get-Item "$tools\trace_${Name}.txt").Length) bytes"
        python "$tools\replay_pipeline.py" "$tools\trace_${Name}.txt"
    } else { 'NO TRACE (the boot did not reach the measurement)' }
} finally {
    $env:KYTY_BREADCRUMBS = $null
    Remove-Item C:\Dev\kyty_trace_on -ErrorAction SilentlyContinue
}
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | ForEach-Object { "LEFTOVER $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
