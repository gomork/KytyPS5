# 12-24: lazy readback (polled file C:\Dev\kyty_lazyreadback_on = on). -Build builds first.
# -Title: title screen only with the switch present from the start. Else one gameplay boot with the file toggled
# A B B A (ab_after_lazy.ps1: absent = every range read back, present = lazy).
param([string]$Name = 'lazy1', [switch]$Build, [switch]$Title, [string[]]$Env = @())
$tools = 'C:\Dev\kyty_tools'
if ($Build) {
    & "$tools\build_main.ps1" *> $null
    if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
}
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | Remove-Item -ErrorAction SilentlyContinue
if ($Title) { New-Item -ItemType File -Path C:\Dev\kyty_lazyreadback_on -Force | Out-Null }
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
        Lines $full 'ErrorDeviceLost|OUT OF ORDER|Fatal|hot read copies' 6
        Lines $full 'lazy readback 2s' 3; Lines $full 'readback 2s:' 1; Lines $full 'fault latency 2s' 1
        Lines $full 'VMA heap' 2
        Lines $full 'walker waits by reader' 1 600
    } else {
        Remove-Item "$tools\bench_log_lazy_ab_full.txt" -ErrorAction SilentlyContinue
        $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 30 -Off -After "$tools\ab_after_lazy.ps1" -LimitSeconds 1500
        ($out | Select-String -Pattern $pick).Line
        $full = "$tools\bench_log_lazy_ab_full.txt"
        if (Test-Path $full) {
            Copy-Item $full "$tools\bench_log_${Name}_ab_full.txt" -Force
            Lines $full 'ErrorDeviceLost|OUT OF ORDER|Fatal|hot read copies' 6
            python "$tools\absplit_ops.py" $full "$tools\ab_marks_lazy.txt" | Select-Object -First 18
            python "$tools\seg_lines.py" $full "$tools\ab_marks_lazy.txt" 330 'lazy readback 2s' 'readback 2s' 'fault latency 2s' 'sync downloads 2s' 'download copies 2s' 'page protection 2s' 'gpu waits by guest queue'
        } else { 'NO A/B LOG (the boot did not reach the measurement)' }
    }
} finally {
    $env:KYTY_BREADCRUMBS = $null
    foreach ($n in $names) { Remove-Item "env:$n" -ErrorAction SilentlyContinue }
    Remove-Item C:\Dev\kyty_lazyreadback_on -ErrorAction SilentlyContinue
}
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | ForEach-Object { "LEFTOVER $($_.Name)" }
Get-ChildItem $tools -Filter "stall_${Name}*" | ForEach-Object { "STALL FILE $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
