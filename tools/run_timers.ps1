# 12-25: which shaders cost the GPU its time? One gameplay boot (walker window batch on), per-shader GPU timers
# switched on for 18 s (ab_after_timers.ps1). Timers slow the frame: read shares, not absolute numbers.
param([string]$Name = 'tm1', [switch]$NoBatch)
$tools = 'C:\Dev\kyty_tools'
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | Remove-Item -ErrorAction SilentlyContinue
$env:KYTY_BREADCRUMBS = '1'
if (-not $NoBatch) { $env:KYTY_WINDOW_BATCH = '1' }
try {
    Remove-Item "$tools\bench_log_timers_full.txt" -ErrorAction SilentlyContinue
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 30 -Off -After "$tools\ab_after_timers.ps1" -LimitSeconds 1500
    ($out | Select-String -Pattern 'game:|record lines|fatal:|TIME LIMIT|stall recorded|emulator exited').Line
    $full = "$tools\bench_log_timers_full.txt"
    if (Test-Path $full) {
        Copy-Item $full "$tools\bench_log_${Name}_full.txt" -Force
        (Select-String -Path $full -Pattern 'ErrorDeviceLost|OUT OF ORDER|Fatal' | Select-Object -First 4).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(200, $_.Length)) }
        python "$tools\absplit_ops.py" $full "$tools\timers_marks.txt"
        python "$tools\seg_lines.py" $full "$tools\timers_marks.txt" 520 'gpu compute time:' 'split pass 1..N times' 'material pass times' 'split census no-wait 2s' 'split pass skip 2s' 'frame breakdown 2s'
    } else { 'NO LOG (the boot did not reach the measurement)' }
} finally {
    $env:KYTY_BREADCRUMBS = $null
    $env:KYTY_WINDOW_BATCH = $null
    Remove-Item C:\Dev\kyty_gpu_timers_on, C:\Dev\kyty_splitnowait_off -ErrorAction SilentlyContinue
}
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | ForEach-Object { "LEFTOVER $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
