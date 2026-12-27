# 12-23: what do the by-address programs cost? Build, then ONE gameplay boot with by-address reads and writes on
# (stage 1, exact: every load still waits) and the run-time pause toggled A B B A x3 in the same scene.
param([string]$Name = 'rtpause1')
$tools = 'C:\Dev\kyty_tools'
$sw    = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on', 'kyty_rtbuf_on', 'kyty_rtbufw_on'
& "$tools\build_main.ps1" *> $null
if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
Remove-Item C:\Dev\kyty_rtbuf_pause -ErrorAction SilentlyContinue
try {
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 30 -Switches $sw -After "$tools\ab_after_rtpause.ps1" -LimitSeconds 1500
    ($out | Select-String -Pattern "^${Name}_game game:|fatal:|TIME LIMIT").Line
} finally {
    Remove-Item C:\Dev\kyty_rtbuf_on, C:\Dev\kyty_rtbufw_on, C:\Dev\kyty_rtbuf_pause -ErrorAction SilentlyContinue
}
$full = "$tools\bench_log_rtpause_ab_full.txt"
"rtbuf lines: " + @(Select-String -Path $full -Pattern '^\[rtbuf\].*by address in the shader').Count
python "$tools\absplit_ops.py" $full "$tools\ab_marks_rtpause.txt"
python "$tools\rtpause_sum.py" $full "$tools\ab_marks_rtpause.txt"
& "$tools\gpuclock\gpuclock.exe" get
