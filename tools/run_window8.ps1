# 12-23: by-address windows, stage 3 (values read back a frame late, pages recorded by the shader, largest
# range per base). No build: copies the installed exe. Title check with everything on and breadcrumbs, then
# ONE gameplay boot with everything on (breadcrumbs with -Crumbs). -Only <hash[,hash]> limits the no-wait shaders.
param([string]$Name = 'window8', [int]$Seconds = 40, [string]$Only = '', [switch]$Crumbs, [switch]$SkipTitle)
$tools = 'C:\Dev\kyty_tools'
$all   = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on', 'kyty_rtbuf_on', 'kyty_rtbufw_on', 'kyty_window_nowait_on'
function Clear-Extra { Remove-Item C:\Dev\kyty_rtbuf_on, C:\Dev\kyty_rtbufw_on, C:\Dev\kyty_window_nowait_on -ErrorAction SilentlyContinue }
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
$env:KYTY_WINDOW_NOWAIT_ONLY = if ($Only) { $Only } else { $null }
try {
    if (-not $SkipTitle) {
        "== title (all on, breadcrumbs)"
        $env:KYTY_BREADCRUMBS = '1'
        try {
            $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_title" -Seconds 40 -Switches $all -LimitSeconds 480
        } finally { $env:KYTY_BREADCRUMBS = $null; Clear-Extra }
        ($out | Select-String -Pattern "^${Name}_title title:|fatal:|TIME LIMIT").Line
        $full = "$tools\bench_log_${Name}_title_full.txt"
        Copy-Item C:\Dev\kyty_play.txt $full -Force
        (Select-String -Path $full -Pattern 'breadcrumbs: recorded|^\[diag\]   #|^Error|invalid buffer').Line | Select-Object -First 12
        (Select-String -Path $full -Pattern 'by-address windows 2s' | Select-Object -Last 3).Line
        $fatal = ($out | Select-String -Pattern 'fatal: (\d+)').Matches | ForEach-Object { [int]$_.Groups[1].Value } | Select-Object -Last 1
        if ($fatal -ne 0 -or ($out | Select-String -Pattern 'TIME LIMIT')) { 'title not clean: stopping'; exit 2 }
    }
    "== gameplay (all on" + $(if ($Crumbs) { ', breadcrumbs)' } else { ')' })
    if ($Crumbs) { $env:KYTY_BREADCRUMBS = '1' }
    try {
        $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds $Seconds -Switches $all -LimitSeconds 900
    } finally { $env:KYTY_BREADCRUMBS = $null; Clear-Extra }
    ($out | Select-String -Pattern "^${Name}_game game:|fatal:|TIME LIMIT").Line
    $full = "$tools\bench_log_${Name}_game_full.txt"
    Copy-Item C:\Dev\kyty_play.txt $full -Force
    (Select-String -Path $full -Pattern 'breadcrumbs: recorded|^\[diag\]   #|^Error|invalid buffer|BufferCache:').Line | Select-Object -First 12
    (Select-String -Path $full -Pattern 'by-address windows 2s' | Select-Object -Last 3).Line
    python "$tools\perop_log.py" $full 12
} finally {
    $env:KYTY_WINDOW_NOWAIT_ONLY = $null
    & "$tools\gpuclock\gpuclock.exe" get
}
