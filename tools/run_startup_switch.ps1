# 12-25: a START-UP switch file (read once when the emulator starts): title 60 s with it, then - only if that is clean -
# one gameplay boot with it (30 s measured, two screenshots, 20 s more). Prints the lines matching -Lines.
#   run_startup_switch.ps1 -Name ex1 -Switch C:\Dev\kyty_exec2_on -Lines 'exec lane 0 2s','exec lane 1 2s' [-TitleOnly]
param([string]$Name = 'ss1', [Parameter(Mandatory)][string]$Switch, [string[]]$Lines = @(), [switch]$TitleOnly, [switch]$NoTitle)
$tools = 'C:\Dev\kyty_tools'
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | Remove-Item -ErrorAction SilentlyContinue
$pick = 'game:|title:|record lines|fatal:|TIME LIMIT|stall recorded|emulator exited'
function Show($full) {
    (Select-String -Path $full -Pattern 'ErrorDeviceLost|OUT OF ORDER|--- (Fatal )?Error ---|^\[exec2\]' | Select-Object -First 6).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(220, $_.Length)) }
    (Select-String -Path $full -Pattern 'frame breakdown 2s' | Select-Object -Last 6).Line
    foreach ($l in $Lines) { (Select-String -Path $full -SimpleMatch $l | Select-Object -Last 3).Line }
}
$env:KYTY_BREADCRUMBS = '1'
try {
    New-Item -ItemType File -Path $Switch -Force | Out-Null
    if (-not $NoTitle) {
        $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_title" -Seconds 60 -Off -LimitSeconds 600
        ($out | Select-String -Pattern $pick).Line
        $full = "$tools\bench_log_${Name}_title_full.txt"
        Copy-Item C:\Dev\kyty_play.txt $full -Force
        Show $full
        $clean = (($out | Out-String) -match 'fatal: 0') -and -not (Select-String -Path $full -Pattern 'ErrorDeviceLost|--- (Fatal )?Error ---' -Quiet)
        if (-not $clean) { 'TITLE NOT CLEAN - gameplay boot skipped'; return }
    }
    if ($TitleOnly) { return }
    '--- gameplay ---'
    New-Item -ItemType File -Path $Switch -Force | Out-Null
    Remove-Item "$tools\bench_log_twoshots_full.txt" -ErrorAction SilentlyContinue
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 30 -Off -After "$tools\ab_after_twoshots.ps1" -LimitSeconds 1500
    ($out | Select-String -Pattern $pick).Line
    $full = "$tools\bench_log_twoshots_full.txt"
    if (Test-Path $full) {
        Copy-Item $full "$tools\bench_log_${Name}_game_full.txt" -Force
        Show "$tools\bench_log_${Name}_game_full.txt"
        python "$tools\perop_log.py" "$tools\bench_log_${Name}_game_full.txt" 12 | Select-Object -First 1
        Get-ChildItem C:\Dev\KytyPS5\_diag_screens -Filter 'two_*' | Sort-Object LastWriteTime | Select-Object -Last 2 | ForEach-Object { "$($_.Name)  $($_.Length) bytes" }
    } else { 'NO GAMEPLAY LOG (the boot did not reach the measurement)' }
} finally {
    $env:KYTY_BREADCRUMBS = $null
    Remove-Item $Switch -ErrorAction SilentlyContinue
}
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | ForEach-Object { "LEFTOVER $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
