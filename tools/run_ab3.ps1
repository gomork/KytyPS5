# 12-24: plain default vs default + chain side by side vs the full stack (by-address, no waits, side by side) in
# ONE gameplay boot (ab3_after.ps1). Uses the installed build.
param([string]$Name = 'ab3a', [string[]]$Env = @())
$tools = 'C:\Dev\kyty_tools'
$sw    = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on', 'kyty_rtbuf_on', 'kyty_rtbufw_on', 'kyty_window_nowait_on'
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
$names = @()
foreach ($pair in $Env) { $n, $v = $pair -split '=', 2; Set-Item "env:$n" $v; $names += $n }
$env:KYTY_BREADCRUMBS = '1'
Remove-Item "$tools\bench_log_ab3_full.txt", C:\Dev\kyty_rtbuf_pause -ErrorAction SilentlyContinue
try {
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 30 -Switches $sw -After "$tools\ab3_after.ps1" -LimitSeconds 1500
    ($out | Select-String -Pattern "^${Name}_game game:|fatal:|TIME LIMIT|stall recorded|emulator exited").Line
} finally {
    $env:KYTY_BREADCRUMBS = $null
    foreach ($n in $names) { Remove-Item "env:$n" -ErrorAction SilentlyContinue }
    Remove-Item C:\Dev\kyty_rtbuf_on, C:\Dev\kyty_rtbufw_on, C:\Dev\kyty_window_nowait_on, C:\Dev\kyty_chainpar_on, C:\Dev\kyty_rtbuf_pause -ErrorAction SilentlyContinue
}
$full = "$tools\bench_log_ab3_full.txt"
if (-not (Test-Path $full)) { 'NO LOG (the boot did not reach the measurement)'; & "$tools\gpuclock\gpuclock.exe" get; exit 1 }
Copy-Item $full "$tools\bench_log_${Name}_ab3_full.txt" -Force
(Select-String -Path $full -Pattern 'ErrorDeviceLost|flag slots' | Select-Object -First 6).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(300, $_.Length)) }
python "$tools\absplit_ops.py" $full "$tools\ab_marks_3.txt"
& "$tools\gpuclock\gpuclock.exe" get
