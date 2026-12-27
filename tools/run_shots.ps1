# 12-25: picture check of a run-time switch file in gameplay (ab_after_shots.ps1): off, on, on, off screenshots taken
# early (short settle, short measurement) so the idle player is still alive.
param([string]$Name = 'sh1', [Parameter(Mandatory)][string]$Switch)
$tools = 'C:\Dev\kyty_tools'
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | Remove-Item -ErrorAction SilentlyContinue
Remove-Item $Switch -ErrorAction SilentlyContinue
$env:KYTY_BREADCRUMBS = '1'
$env:KYTY_AB_SWITCH   = $Switch
try {
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 6 -Off -After "$tools\ab_after_shots.ps1" -LimitSeconds 1500
    ($out | Select-String -Pattern 'game:|record lines|fatal:|TIME LIMIT|stall recorded|emulator exited').Line
    $full = "$tools\bench_log_shots_full.txt"
    if (Test-Path $full) {
        (Select-String -Path $full -Pattern 'ErrorDeviceLost|OUT OF ORDER|Fatal' | Select-Object -First 4).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(200, $_.Length)) }
    }
    Get-ChildItem C:\Dev\KytyPS5\_diag_screens -Filter 'shots_*' | Sort-Object LastWriteTime | Select-Object -Last 4 | ForEach-Object { "$($_.Name)  $($_.Length) bytes" }
} finally {
    $env:KYTY_BREADCRUMBS = $null
    $env:KYTY_AB_SWITCH   = $null
    Remove-Item $Switch -ErrorAction SilentlyContinue
}
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | ForEach-Object { "LEFTOVER $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
