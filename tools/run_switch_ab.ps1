# 12-25: same-boot A/B of a run-time switch file, with the walker window batch and the idle-gap diag on.
#   run_switch_ab.ps1 -Name sf1 -Switch C:\Dev\kyty_splitflush_on [-Build] [-Title] [-Env A=1,B=2] [-Lines 'pattern',...]
# -Title: title screen only, the switch present from the start (60 s). Else gameplay, A B B A x 3 (ab_after_switch.ps1).
param([string]$Name = 'sw1', [Parameter(Mandatory)][string]$Switch, [switch]$Build, [switch]$Title, [string[]]$Env = @(),
      [string[]]$Lines = @('walker window batch 2s'), [string[]]$Also = @())
# -Also: switch files that are present for the whole boot (created after the clean-up, removed at the end).
$tools = 'C:\Dev\kyty_tools'
if ($Build) {
    & "$tools\build_main.ps1" *> $null
    if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
}
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | Remove-Item -ErrorAction SilentlyContinue
Remove-Item $Switch -ErrorAction SilentlyContinue
if ($Title) { New-Item -ItemType File -Path $Switch -Force | Out-Null }
foreach ($f in $Also) { New-Item -ItemType File -Path $f -Force | Out-Null }
$names = @('KYTY_BREADCRUMBS', 'KYTY_DIAG_IDLE', 'KYTY_WINDOW_BATCH', 'KYTY_AB_SWITCH')
$env:KYTY_BREADCRUMBS  = '1'
$env:KYTY_DIAG_IDLE    = '1'
$env:KYTY_WINDOW_BATCH = '1'
$env:KYTY_AB_SWITCH    = $Switch
foreach ($pair in $Env) { $n, $v = $pair -split '=', 2; Set-Item "env:$n" $v; $names += $n }
$pick = 'game:|title:|record lines|fatal:|TIME LIMIT|stall recorded|emulator exited'
try {
    if ($Title) {
        $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_title" -Seconds 60 -Off -LimitSeconds 600
        ($out | Select-String -Pattern $pick).Line
        $full = "$tools\bench_log_${Name}_title_full.txt"
        Copy-Item C:\Dev\kyty_play.txt $full -Force
        (Select-String -Path $full -Pattern 'ErrorDeviceLost|OUT OF ORDER|Fatal' | Select-Object -First 6).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(200, $_.Length)) }
        (Select-String -Path $full -Pattern 'frame breakdown 2s' | Select-Object -Last 3).Line
        python "$tools\idle_lines.py" $full 4
    } else {
        Remove-Item "$tools\bench_log_switch_ab_full.txt" -ErrorAction SilentlyContinue
        $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 30 -Off -After "$tools\ab_after_switch.ps1" -LimitSeconds 1500
        ($out | Select-String -Pattern $pick).Line
        $full = "$tools\bench_log_switch_ab_full.txt"
        if (Test-Path $full) {
            Copy-Item $full "$tools\bench_log_${Name}_ab_full.txt" -Force
            Copy-Item "$tools\ab_marks_switch.txt" "$tools\ab_marks_${Name}.txt" -Force
            (Select-String -Path $full -Pattern 'ErrorDeviceLost|OUT OF ORDER|Fatal' | Select-Object -First 6).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(200, $_.Length)) }
            python "$tools\absplit_ops.py" $full "$tools\ab_marks_switch.txt"
            python "$tools\seg_idle.py" $full "$tools\ab_marks_switch.txt"
            if ($Lines.Count) { python "$tools\seg_lines.py" $full "$tools\ab_marks_switch.txt" 420 @Lines }
        } else { 'NO A/B LOG (the boot did not reach the measurement)' }
    }
} finally {
    foreach ($n in $names) { Remove-Item "env:$n" -ErrorAction SilentlyContinue }
    Remove-Item $Switch -ErrorAction SilentlyContinue
    foreach ($f in $Also) { Remove-Item $f -ErrorAction SilentlyContinue }
}
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | ForEach-Object { "LEFTOVER $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
