# 12-24: the default programs with chain dispatches side by side ON FROM THE START (title, menus, load, gameplay):
# one gameplay boot with the pipeline switches + kyty_chainpar_on, per-operation numbers at the end.
param([string]$Name = 'cpboot1', [string[]]$Env = @(), [int]$Seconds = 60)
$tools = 'C:\Dev\kyty_tools'
$sw    = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on', 'kyty_chainpar_on'
Remove-Item C:\Dev\kyty_rtbuf_on, C:\Dev\kyty_rtbufw_on, C:\Dev\kyty_window_nowait_on, C:\Dev\kyty_rtbuf_pause -ErrorAction SilentlyContinue
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
$names = @()
foreach ($pair in $Env) { $n, $v = $pair -split '=', 2; Set-Item "env:$n" $v; $names += $n }
$env:KYTY_BREADCRUMBS = '1'
try {
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds $Seconds -Switches $sw -LimitSeconds 1200
    ($out | Select-String -Pattern "^${Name}_game game:|fatal:|TIME LIMIT|stall recorded|emulator exited").Line
} finally {
    $env:KYTY_BREADCRUMBS = $null
    foreach ($n in $names) { Remove-Item "env:$n" -ErrorAction SilentlyContinue }
    Remove-Item C:\Dev\kyty_chainpar_on -ErrorAction SilentlyContinue
}
$full = "$tools\bench_log_${Name}_game_full.txt"
Copy-Item C:\Dev\kyty_play.txt $full -Force
(Select-String -Path $full -Pattern 'ErrorDeviceLost|^\[chainpar\] shader .* from now|^\[label\]' | Select-Object -First 10).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(200, $_.Length)) }
(Select-String -Path $full -Pattern 'compute batches 2s|thread-count dispatches 2s' | Select-Object -Last 2).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(420, $_.Length)) }
python "$tools\perop_log.py" $full 12 | Select-Object -First 1
& "$tools\gpuclock\gpuclock.exe" get
