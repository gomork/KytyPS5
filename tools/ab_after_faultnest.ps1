# Same-session comparison of "the execution thread goes on during a game fault's download" (file
# C:\Dev\kyty_faultnest_off present = off): one sync trace of 42 s with it on, then one with it off.
# Usage: as bench_exe.ps1 -After. Results: C:\Dev\kyty_tools\trace_sync_nest_on.txt / _off.txt.
$tools = 'C:\Dev\kyty_tools'
$off   = 'C:\Dev\kyty_faultnest_off'
function Record-Trace([string]$Name) {
    Remove-Item C:\Dev\kyty_trace_sync.txt -ErrorAction SilentlyContinue
    New-Item -ItemType File -Path C:\Dev\kyty_trace_sync_on -Force | Out-Null
    Start-Sleep 44
    Remove-Item C:\Dev\kyty_trace_sync_on -ErrorAction SilentlyContinue
    Start-Sleep 5   # the trace file closes at the next 2 s report
    Copy-Item C:\Dev\kyty_trace_sync.txt "$tools\$Name" -Force
}
Remove-Item $off -ErrorAction SilentlyContinue
Start-Sleep 3
& "$tools\kyty_input.ps1" -WaitMs 100 -Name "faultnest_on" | Out-Null
Record-Trace 'trace_sync_nest_on.txt'
New-Item -ItemType File -Path $off -Force | Out-Null
Start-Sleep 4
& "$tools\kyty_input.ps1" -WaitMs 100 -Name "faultnest_off" | Out-Null
Record-Trace 'trace_sync_nest_off.txt'
Remove-Item $off -ErrorAction SilentlyContinue
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_faultnest_ab.txt" -Force
