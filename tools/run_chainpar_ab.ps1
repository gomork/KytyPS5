# 12-24: what do chain dispatches side by side gain? ONE gameplay boot with everything on (no-wait included) and
# the chainpar switch toggled A B B A x3 in the same scene (ab_after_chainpar.ps1). -Build builds first.
# -Env 'NAME=value',...  (e.g. KYTY_DIAG_GPU_TIMERS=1, KYTY_CHAINPAR=6)
param([string]$Name = 'cpab1', [string[]]$Env = @(), [switch]$Build, [switch]$Plain)   # -Plain: the default programs (pipeline switches only)
$tools = 'C:\Dev\kyty_tools'
$sw    = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on', 'kyty_rtbuf_on', 'kyty_rtbufw_on', 'kyty_window_nowait_on'
$after = "$tools\ab_after_chainpar.ps1"
if ($Plain) { $sw = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on'; $after = "$tools\ab_after_chainpar_plain.ps1" }
if ($Build) {
    & "$tools\build_main.ps1" *> $null
    if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
}
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
$names = @()
foreach ($pair in $Env) { $n, $v = $pair -split '=', 2; Set-Item "env:$n" $v; $names += $n }
$env:KYTY_BREADCRUMBS = '1'
Remove-Item "$tools\bench_log_chainpar_ab_full.txt" -ErrorAction SilentlyContinue
try {
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 30 -Switches $sw -After $after -LimitSeconds 1500
    ($out | Select-String -Pattern "^${Name}_game game:|fatal:|TIME LIMIT|stall recorded|emulator exited").Line
} finally {
    $env:KYTY_BREADCRUMBS = $null
    foreach ($n in $names) { Remove-Item "env:$n" -ErrorAction SilentlyContinue }
    Remove-Item C:\Dev\kyty_rtbuf_on, C:\Dev\kyty_rtbufw_on, C:\Dev\kyty_window_nowait_on, C:\Dev\kyty_chainpar_on -ErrorAction SilentlyContinue
}
$full = "$tools\bench_log_chainpar_ab_full.txt"
if (-not (Test-Path $full)) { 'NO A/B LOG (the boot did not reach the measurement)'; & "$tools\gpuclock\gpuclock.exe" get; exit 1 }
Copy-Item $full "$tools\bench_log_${Name}_ab_full.txt" -Force
(Select-String -Path $full -Pattern 'ErrorDeviceLost|flag slots' | Select-Object -First 6).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(300, $_.Length)) }
python "$tools\absplit_ops.py" $full "$tools\ab_marks_chainpar.txt"
python "$tools\nowait_sum.py" $full "$tools\ab_marks_chainpar.txt"
& "$tools\gpuclock\gpuclock.exe" get
