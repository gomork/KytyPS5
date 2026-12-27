# 12-26: same-boot A/B of a run-time switch file AT THE TITLE SCREEN (a steady scene: no scripted events as in gameplay).
# As run_switch_ab.ps1's gameplay branch (A B B A x 3, ab_after_switch.ps1), without the key presses.
#   run_switch_ab_title.ps1 -Name x -Switch C:\Dev\kyty_some_on [-Env A=1,B=2] [-Lines 'pattern',...] [-Also file,...]
param([string]$Name = 'swt1', [Parameter(Mandatory)][string]$Switch, [string[]]$Env = @(), [string[]]$Lines = @(), [string[]]$Also = @())
$tools = 'C:\Dev\kyty_tools'
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | Remove-Item -ErrorAction SilentlyContinue
Remove-Item $Switch -ErrorAction SilentlyContinue
foreach ($f in $Also) { New-Item -ItemType File -Path $f -Force | Out-Null }
$names = @('KYTY_BREADCRUMBS', 'KYTY_DIAG_IDLE', 'KYTY_AB_SWITCH')
$env:KYTY_BREADCRUMBS = '1'
$env:KYTY_DIAG_IDLE   = '1'
$env:KYTY_AB_SWITCH   = $Switch
foreach ($pair in $Env) { $n, $v = $pair -split '=', 2; Set-Item "env:$n" $v; $names += $n }
try {
    Remove-Item "$tools\bench_log_switch_ab_full.txt" -ErrorAction SilentlyContinue
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_title" -Seconds 30 -Off -After "$tools\ab_after_switch.ps1" -LimitSeconds 1200
    ($out | Select-String -Pattern 'title:|record lines|fatal:|TIME LIMIT|stall recorded|emulator exited').Line
    $full = "$tools\bench_log_switch_ab_full.txt"
    if (Test-Path $full) {
        Copy-Item $full "$tools\bench_log_${Name}_ab_full.txt" -Force
        Copy-Item "$tools\ab_marks_switch.txt" "$tools\ab_marks_${Name}.txt" -Force
        (Select-String -Path $full -Pattern 'ErrorDeviceLost|OUT OF ORDER|Fatal' | Select-Object -First 6).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(200, $_.Length)) }
        python "$tools\absplit_ops.py" $full "$tools\ab_marks_switch.txt"
        python "$tools\seg_timeline.py" $full "$tools\ab_marks_switch.txt"
        if ($Lines.Count) { python "$tools\seg_lines.py" $full "$tools\ab_marks_switch.txt" 330 @Lines }
    } else { 'NO A/B LOG (the boot did not reach the measurement)' }
} finally {
    foreach ($n in $names) { Remove-Item "env:$n" -ErrorAction SilentlyContinue }
    Remove-Item $Switch -ErrorAction SilentlyContinue
    foreach ($f in $Also) { Remove-Item $f -ErrorAction SilentlyContinue }
}
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | ForEach-Object { "LEFTOVER $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
