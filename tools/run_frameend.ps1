# 12-25: what ends a frame? One gameplay boot with the walker window batch and KYTY_DIAG_IDLE=1; a sync trace of ~26 s
# with the execution thread's idle gaps (ab_after_trace.ps1), analysed by frame_end.py / frame_big.py.
# -Switch <file>: a second trace with that run-time switch file present (same boot). -Build builds first.
param([string]$Name = 'fe1', [switch]$Build, [switch]$NoBatch, [string]$Switch = '')
$tools = 'C:\Dev\kyty_tools'
if ($Build) {
    & "$tools\build_main.ps1" *> $null
    if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
}
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | Remove-Item -ErrorAction SilentlyContinue
$env:KYTY_BREADCRUMBS = '1'
$env:KYTY_DIAG_IDLE   = '1'
if (-not $NoBatch) { $env:KYTY_WINDOW_BATCH = '1' }
if ($Switch) { $env:KYTY_AB_SWITCH = $Switch }
try {
    Remove-Item "$tools\trace_frameend.txt", "$tools\trace_frameend_on.txt", "$tools\bench_log_frameend_full.txt" -ErrorAction SilentlyContinue
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 30 -Off -After "$tools\ab_after_trace.ps1" -LimitSeconds 1500
    ($out | Select-String -Pattern 'game:|record lines|fatal:|TIME LIMIT|stall recorded|emulator exited').Line
    $full = "$tools\bench_log_frameend_full.txt"
    if (Test-Path $full) {
        Copy-Item $full "$tools\bench_log_${Name}_full.txt" -Force
        (Select-String -Path $full -Pattern 'ErrorDeviceLost|OUT OF ORDER|Fatal' | Select-Object -First 4).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(200, $_.Length)) }
        python "$tools\idle_lines.py" $full 34
        foreach ($suffix in '', '_on') {
            $trace = "$tools\trace_frameend$suffix.txt"
            if (-not (Test-Path $trace)) { continue }
            Copy-Item $trace "$tools\trace_${Name}$suffix.txt" -Force
            "=== trace$suffix"
            python "$tools\frame_end.py" $trace 4 | Select-Object -First 9
            python "$tools\frame_big.py" $trace 8 | Select-Object -First 10
        }
    } else { 'NO TRACE (the boot did not reach the measurement)' }
} finally {
    $env:KYTY_BREADCRUMBS = $null
    $env:KYTY_DIAG_IDLE   = $null
    $env:KYTY_WINDOW_BATCH = $null
    $env:KYTY_AB_SWITCH   = $null
    Remove-Item C:\Dev\kyty_trace_sync_on -ErrorAction SilentlyContinue
    if ($Switch) { Remove-Item $Switch -ErrorAction SilentlyContinue }
}
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | ForEach-Object { "LEFTOVER $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
