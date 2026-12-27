# 12-24: default-path check of a build against a base build: one gameplay boot each with only the three pipeline
# switches (no by-address programs, no no-wait), per-operation numbers of both.
param([string]$New = 'nwab3', [string]$Base = 'base1', [int]$Seconds = 40)
$tools = 'C:\Dev\kyty_tools'
$sw    = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on'
Remove-Item C:\Dev\kyty_rtbuf_on, C:\Dev\kyty_rtbufw_on, C:\Dev\kyty_window_nowait_on, C:\Dev\kyty_rtbuf_pause -ErrorAction SilentlyContinue
foreach ($name in $New, $Base) {
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$name.exe" -Tag "plain_${name}_game" -Game -Seconds $Seconds -Switches $sw -LimitSeconds 900
    ($out | Select-String -Pattern "^plain_${name}_game game:|fatal:|TIME LIMIT").Line
    $full = "$tools\bench_log_plain_${name}_game_full.txt"
    Copy-Item C:\Dev\kyty_play.txt $full -Force
    python "$tools\perop_log.py" $full 12 | Select-Object -First 1
}
& "$tools\gpuclock\gpuclock.exe" get
