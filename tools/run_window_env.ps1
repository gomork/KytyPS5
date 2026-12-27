# 12-24: build, then ONE gameplay boot with everything on (by-address + no-wait bounds), breadcrumbs, and extra
# environment variables: -Env 'NAME=value','NAME2=value'.
param([string]$Name = 'wenv1', [string[]]$Env = @(), [int]$Seconds = 40)
$tools = 'C:\Dev\kyty_tools'
$all   = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on', 'kyty_rtbuf_on', 'kyty_rtbufw_on', 'kyty_window_nowait_on'
& "$tools\build_main.ps1" *> $null
if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
$names = @()
foreach ($pair in $Env) { $n, $v = $pair -split '=', 2; Set-Item "env:$n" $v; $names += $n }
$env:KYTY_BREADCRUMBS = '1'
try {
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds $Seconds -Switches $all -LimitSeconds 900
    ($out | Select-String -Pattern "^${Name}_game game:|fatal:|TIME LIMIT").Line
} finally {
    $env:KYTY_BREADCRUMBS = $null
    foreach ($n in $names) { Remove-Item "env:$n" -ErrorAction SilentlyContinue }
    Remove-Item C:\Dev\kyty_rtbuf_on, C:\Dev\kyty_rtbufw_on, C:\Dev\kyty_window_nowait_on -ErrorAction SilentlyContinue
}
$full = "$tools\bench_log_${Name}_game_full.txt"
Copy-Item C:\Dev\kyty_play.txt $full -Force
(Select-String -Path $full -Pattern '^\[window\]|breadcrumbs: recorded|^\[diag\]   #|ErrorDeviceLost|flag slots' | Select-Object -First 12).Line | ForEach-Object { $_.Substring(0, [Math]::Min(300, $_.Length)) }
(Select-String -Path $full -Pattern 'by-address windows 2s' | Select-Object -Last 2).Line | ForEach-Object { $_.Substring(0, [Math]::Min(330, $_.Length)) }
python "$tools\perop_log.py" $full 12
& "$tools\gpuclock\gpuclock.exe" get
