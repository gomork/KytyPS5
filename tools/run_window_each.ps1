# 12-23: by-address windows, stage 2: which shader hangs the title's scene change when it does not wait?
# One title boot per shader (no build: the given exe), breadcrumbs on, all switches, KYTY_WINDOW_NOWAIT_ONLY=<hash>.
param([string]$Exe = 'window6', [string[]]$Hashes = @('cb9ae72eee6f8215', 'd18adac417c5bda2', 'f733f4ddd4c445cc', '78272daf629b667c', 'fb3ca6c727da6121'),
      [int]$Seconds = 40)
$tools = 'C:\Dev\kyty_tools'
$all   = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on', 'kyty_rtbuf_on', 'kyty_rtbufw_on', 'kyty_window_nowait_on'
function Clear-Extra { Remove-Item C:\Dev\kyty_rtbuf_on, C:\Dev\kyty_rtbufw_on, C:\Dev\kyty_window_nowait_on -ErrorAction SilentlyContinue }
foreach ($hash in $Hashes) {
    $short = $hash.Substring(0, 4)
    "== only $hash"
    $env:KYTY_WINDOW_NOWAIT_ONLY = $hash
    $env:KYTY_BREADCRUMBS = '1'
    try {
        $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Exe.exe" -Tag "${Exe}_only_$short" -Seconds $Seconds -Switches $all -LimitSeconds 480
    } finally { $env:KYTY_BREADCRUMBS = $null; $env:KYTY_WINDOW_NOWAIT_ONLY = $null; Clear-Extra }
    ($out | Select-String -Pattern "title:|fatal:|TIME LIMIT").Line
    $full = "$tools\bench_log_${Exe}_only_${short}_title_full.txt"
    Copy-Item C:\Dev\kyty_play.txt $full -Force
    (Select-String -Path $full -Pattern 'breadcrumbs: recorded|^\[diag\]   #').Line | Select-Object -First 6
    (Select-String -Path $full -Pattern 'by-address windows 2s' | Select-Object -Last 2).Line
    (Select-String -Path $full -Pattern 'frame breakdown 2s' | Select-Object -Last 1).Line
}
& "$tools\gpuclock\gpuclock.exe" get
