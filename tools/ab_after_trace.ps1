# 12-25: a sync trace of ~26 s of gameplay with the idle gaps in it (KYTY_DIAG_IDLE=1; "I" lines).
# With $env:KYTY_AB_SWITCH (a run-time switch file): a second trace of ~26 s with that file present.
# Usage: as bench_exe.ps1 -After. Output: trace_frameend.txt (+ trace_frameend_on.txt), bench_log_frameend_full.txt.
$tools = 'C:\Dev\kyty_tools'
function Take-Trace([string]$Out) {
    if (Test-Path C:\Dev\kyty_trace_sync.txt) { Move-Item C:\Dev\kyty_trace_sync.txt "$tools\trace_sync_before_$(Get-Date -Format yyyyMMdd_HHmmss).txt" -Force }
    New-Item -ItemType File -Path C:\Dev\kyty_trace_sync_on -Force | Out-Null
    Start-Sleep 26
    Remove-Item C:\Dev\kyty_trace_sync_on -ErrorAction SilentlyContinue
    Start-Sleep 5
    Copy-Item C:\Dev\kyty_trace_sync.txt $Out -Force
}
Start-Sleep 30
Take-Trace "$tools\trace_frameend.txt"
if ($env:KYTY_AB_SWITCH) {
    New-Item -ItemType File -Path $env:KYTY_AB_SWITCH -Force | Out-Null
    Start-Sleep 5
    Take-Trace "$tools\trace_frameend_on.txt"
    Remove-Item $env:KYTY_AB_SWITCH -ErrorAction SilentlyContinue
}
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_frameend_full.txt" -Force
