# 12-23: one exe, three gameplay boots without breadcrumbs: no run-time buffers / read-only ones / written too.
param([string]$Name = 'window2', [int]$Seconds = 30)
$tools = 'C:\Dev\kyty_tools'
$base  = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on'
$sets  = [ordered]@{ off = $base; r = $base + 'kyty_rtbuf_on'; rw = $base + 'kyty_rtbuf_on' + 'kyty_rtbufw_on' }
foreach ($key in $sets.Keys) {
    "== $key"
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_$key" -Game -Seconds $Seconds -Switches $sets[$key] -LimitSeconds 1500
    ($out | Select-String -Pattern "^${Name}_$key game:|fatal:|TIME LIMIT").Line
    Remove-Item C:\Dev\kyty_rtbuf_on, C:\Dev\kyty_rtbufw_on -ErrorAction SilentlyContinue
    Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_${Name}_${key}_full.txt" -Force
    "error lines: " + (Select-String -Path "$tools\bench_log_${Name}_${key}_full.txt" -Pattern 'Fatal Error|Error ---|DeviceLost').Count
    python "$tools\perop_log.py" "$tools\bench_log_${Name}_${key}_full.txt" 12
}
& "$tools\gpuclock\gpuclock.exe" get
