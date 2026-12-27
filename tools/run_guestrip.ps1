# 12-25: one gameplay boot with the walker window batch on from the start (KYTY_WINDOW_BATCH=1); in gameplay the
# busiest threads' RIP histograms are taken (guestrip_after.ps1). -NoBatch: without the batch.
param([string]$Name = 'grip1', [switch]$NoBatch)
$tools = 'C:\Dev\kyty_tools'
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | Remove-Item -ErrorAction SilentlyContinue
$env:KYTY_BREADCRUMBS = '1'
if (-not $NoBatch) { $env:KYTY_WINDOW_BATCH = '1' }
try {
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 30 -Off -After "$tools\guestrip_after.ps1" -LimitSeconds 1500
    ($out | Select-String -Pattern 'game:|record lines|fatal:|TIME LIMIT|stall recorded|emulator exited').Line
} finally {
    $env:KYTY_BREADCRUMBS = $null
    $env:KYTY_WINDOW_BATCH = $null
}
$full = "$tools\bench_log_guestrip_full.txt"
if (Test-Path $full) {
    Copy-Item $full "$tools\bench_log_${Name}_full.txt" -Force
    (Select-String -Path $full -Pattern 'ErrorDeviceLost|OUT OF ORDER|Fatal' | Select-Object -First 4).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(200, $_.Length)) }
    foreach ($pattern in 'frame breakdown 2s', 'pipeline 2s', 'walker window batch 2s', 'fault latency 2s') {
        (Select-String -Path $full -Pattern $pattern | Select-Object -Last 2).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(420, $_.Length)) }
    }
    python "$tools\perop_log.py" $full 12 | Select-Object -First 1
}
Get-Content "$tools\guestrip_threads.txt" -ErrorAction SilentlyContinue
Get-ChildItem $tools -Filter 'guestrip_*.txt' | Where-Object { $_.Name -ne 'guestrip_threads.txt' } | ForEach-Object { "== $($_.Name)"; Get-Content $_.FullName | Select-Object -First 14 }
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | ForEach-Object { "LEFTOVER $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
