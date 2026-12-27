# 12-25: does the wait for the next virtual vblank set the frame rate? One gameplay boot with the walker window batch
# and the idle-gap diag on; [diag] file C:\Dev\kyty_vblank_x4 toggled A B B A (ab_after_vblank.ps1).
param([string]$Name = 'vb1', [switch]$Build, [switch]$NoBatch)
$tools = 'C:\Dev\kyty_tools'
if ($Build) {
    & "$tools\build_main.ps1" *> $null
    if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
}
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | Remove-Item -ErrorAction SilentlyContinue
Remove-Item C:\Dev\kyty_vblank_x4 -ErrorAction SilentlyContinue
$env:KYTY_BREADCRUMBS = '1'
$env:KYTY_DIAG_IDLE   = '1'
if (-not $NoBatch) { $env:KYTY_WINDOW_BATCH = '1' }
try {
    Remove-Item "$tools\bench_log_vblank_ab_full.txt" -ErrorAction SilentlyContinue
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 30 -Off -After "$tools\ab_after_vblank.ps1" -LimitSeconds 1500
    ($out | Select-String -Pattern 'game:|record lines|fatal:|TIME LIMIT|stall recorded|emulator exited').Line
    $full = "$tools\bench_log_vblank_ab_full.txt"
    if (Test-Path $full) {
        Copy-Item $full "$tools\bench_log_${Name}_ab_full.txt" -Force
        (Select-String -Path $full -Pattern 'ErrorDeviceLost|OUT OF ORDER|Fatal' | Select-Object -First 4).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(200, $_.Length)) }
        python "$tools\absplit_ops.py" $full "$tools\ab_marks_vblank.txt"
        python "$tools\seg_idle.py" $full "$tools\ab_marks_vblank.txt"
    } else { 'NO A/B LOG (the boot did not reach the measurement)' }
} finally {
    $env:KYTY_BREADCRUMBS = $null
    $env:KYTY_DIAG_IDLE   = $null
    $env:KYTY_WINDOW_BATCH = $null
    Remove-Item C:\Dev\kyty_vblank_x4 -ErrorAction SilentlyContinue
}
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$|^kyty_vblank_x4$' } | ForEach-Object { "LEFTOVER $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
