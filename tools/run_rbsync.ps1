# 12-24: walker loads synchronized by one readback batch (file C:\Dev\kyty_readbacksync_off = off). -Build builds
# first. -Title: title screen only (first check of a change to what the execution thread waits for). Else one
# gameplay boot with the opt-out toggled A B B A (ab_after_rbsync.ps1).
param([string]$Name = 'rbs1', [switch]$Build, [switch]$Title, [string[]]$Env = @())
$tools = 'C:\Dev\kyty_tools'
if ($Build) {
    & "$tools\build_main.ps1" *> $null
    if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
}
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off)$|^kyty_rtbuf_pause$' } | Remove-Item -ErrorAction SilentlyContinue
$names = @()
foreach ($pair in $Env) { $n, $v = $pair -split '=', 2; Set-Item "env:$n" $v; $names += $n }
$env:KYTY_BREADCRUMBS = '1'
$pick = 'game:|title:|record lines|fatal:|TIME LIMIT|stall recorded|emulator exited'
function Lines($full, $pattern, $n, $w = 420) {
    (Select-String -Path $full -Pattern $pattern | Select-Object -Last $n).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min($w, $_.Length)) }
}
try {
    if ($Title) {
        $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_title" -Seconds 60 -Off -LimitSeconds 600
        ($out | Select-String -Pattern $pick).Line
        $full = "$tools\bench_log_${Name}_title_full.txt"
        Copy-Item C:\Dev\kyty_play.txt $full -Force
        Lines $full 'ErrorDeviceLost|OUT OF ORDER|Fatal' 4
        Lines $full 'readback sync 2s' 3
        Lines $full 'readback 2s' 1
        Lines $full 'walker waits by reader' 1 600
    } else {
        Remove-Item "$tools\bench_log_rbsync_ab_full.txt" -ErrorAction SilentlyContinue
        $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 30 -Off -After "$tools\ab_after_rbsync.ps1" -LimitSeconds 1500
        ($out | Select-String -Pattern $pick).Line
        $full = "$tools\bench_log_rbsync_ab_full.txt"
        if (Test-Path $full) {
            Copy-Item $full "$tools\bench_log_${Name}_ab_full.txt" -Force
            Lines $full 'ErrorDeviceLost|OUT OF ORDER|Fatal' 4
            python "$tools\absplit_ops.py" $full "$tools\ab_marks_rbsync.txt" | Select-Object -First 18
            python "$tools\seg_lines.py" $full "$tools\ab_marks_rbsync.txt" 330 'readback sync 2s' 'walker slow loads 2s' 'walker waits by reader' 'gpu waits by guest queue' 'readback 2s'
        } else { 'NO A/B LOG (the boot did not reach the measurement)' }
    }
} finally {
    $env:KYTY_BREADCRUMBS = $null
    foreach ($n in $names) { Remove-Item "env:$n" -ErrorAction SilentlyContinue }
    Remove-Item C:\Dev\kyty_readbacksync_off -ErrorAction SilentlyContinue
}
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off)$' } | ForEach-Object { "LEFTOVER $($_.Name)" }
Get-ChildItem $tools -Filter "stall_${Name}*" | ForEach-Object { "STALL FILE $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
