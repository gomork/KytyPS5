# 12-23: by-address windows, stage 2. Build, title check with everything on, then four gameplay boots of the
# same exe without breadcrumbs: off / read-only by address / written too / written too and not waiting.
param([string]$Name = 'window3', [int]$Seconds = 30, [string]$Only = '')
$tools = 'C:\Dev\kyty_tools'
$base  = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on'
$extra = 'kyty_rtbuf_on', 'kyty_rtbufw_on', 'kyty_window_nowait_on'
$env:KYTY_WINDOW_NOWAIT_ONLY = if ($Only) { $Only } else { $null }
& "$tools\build_main.ps1" *> $null
if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
function Clear-Extra { Remove-Item C:\Dev\kyty_rtbuf_on, C:\Dev\kyty_rtbufw_on, C:\Dev\kyty_window_nowait_on -ErrorAction SilentlyContinue }
"== title (all on, breadcrumbs)"
$env:KYTY_BREADCRUMBS = '1'
try {
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_title" -Seconds 40 -Switches ($base + $extra) -LimitSeconds 480
} finally { $env:KYTY_BREADCRUMBS = $null; Clear-Extra }
($out | Select-String -Pattern "^${Name}_title title:|fatal:|TIME LIMIT").Line
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_${Name}_title_full.txt" -Force
(Select-String -Path C:\Dev\kyty_play.txt -Pattern 'breadcrumbs: recorded|^\[diag\]   #').Line | Select-Object -First 12
(Select-String -Path C:\Dev\kyty_play.txt -Pattern 'by-address windows 2s' | Select-Object -Last 2).Line
$fatal = ($out | Select-String -Pattern 'fatal: (\d+)').Matches | ForEach-Object { [int]$_.Groups[1].Value } | Select-Object -Last 1
if ($fatal -ne 0 -or ($out | Select-String -Pattern 'TIME LIMIT')) { 'title not clean: stopping'; $env:KYTY_WINDOW_NOWAIT_ONLY = $null; exit 2 }
$sets = [ordered]@{ off = $base; r = $base + 'kyty_rtbuf_on'; rw = $base + 'kyty_rtbuf_on' + 'kyty_rtbufw_on'; nowait = $base + $extra }
foreach ($key in $sets.Keys) {
    "== $key"
    try {
        $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_$key" -Game -Seconds $Seconds -Switches $sets[$key] -LimitSeconds 900
    } finally { Clear-Extra }
    ($out | Select-String -Pattern "^${Name}_$key game:|fatal:|TIME LIMIT").Line
    $full = "$tools\bench_log_${Name}_${key}_full.txt"
    Copy-Item C:\Dev\kyty_play.txt $full -Force
    "error lines: " + (Select-String -Path $full -Pattern 'Fatal Error|Error ---|DeviceLost').Count
    (Select-String -Path $full -Pattern 'by-address windows 2s' | Select-Object -Last 1).Line
    python "$tools\perop_log.py" $full 12
}
$env:KYTY_WINDOW_NOWAIT_ONLY = $null
& "$tools\gpuclock\gpuclock.exe" get
