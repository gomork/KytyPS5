# 12-24: what does not waiting gain or cost? Build, then ONE gameplay boot with everything on and the no-wait
# switch toggled A B B A x3 in the same scene (absent = the chain waits, present = it does not).
# -Env 'NAME=value',...  (e.g. KYTY_DIAG_GPU_TIMERS=1 for GPU time by program and recorder)
param([string]$Name = 'nwab1', [string[]]$Env = @())
$tools = 'C:\Dev\kyty_tools'
$sw    = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on', 'kyty_rtbuf_on', 'kyty_rtbufw_on', 'kyty_window_nowait_on'
& "$tools\build_main.ps1" *> $null
if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
$names = @()
foreach ($pair in $Env) { $n, $v = $pair -split '=', 2; Set-Item "env:$n" $v; $names += $n }
$env:KYTY_BREADCRUMBS = '1'
try {
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 30 -Switches $sw -After "$tools\ab_after_window.ps1" -LimitSeconds 1500
    ($out | Select-String -Pattern "^${Name}_game game:|fatal:|TIME LIMIT").Line
} finally {
    $env:KYTY_BREADCRUMBS = $null
    foreach ($n in $names) { Remove-Item "env:$n" -ErrorAction SilentlyContinue }
    Remove-Item C:\Dev\kyty_rtbuf_on, C:\Dev\kyty_rtbufw_on, C:\Dev\kyty_window_nowait_on -ErrorAction SilentlyContinue
}
$full = "$tools\bench_log_window_ab_full.txt"
Copy-Item $full "$tools\bench_log_${Name}_ab_full.txt" -Force
(Select-String -Path $full -Pattern 'breadcrumbs: recorded|^\[diag\]   #|ErrorDeviceLost|stored outside|fills NO flat' | Select-Object -First 8).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(300, $_.Length)) }
python "$tools\absplit_ops.py" $full "$tools\ab_marks_window.txt"
python "$tools\nowait_sum.py" $full "$tools\ab_marks_window.txt"
& "$tools\gpuclock\gpuclock.exe" get
