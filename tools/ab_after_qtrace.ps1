# 12-25: the queue trace (C:\Dev\kyty_trace_on -> C:\Dev\kyty_trace_queues.txt) under the staged pipeline: 30 s settle,
# then 30 s of trace early in gameplay. Usage: as bench_exe.ps1 -After. Output: trace_qtrace.txt, bench_log_qtrace_full.txt.
$tools = 'C:\Dev\kyty_tools'
$t = 'C:\Dev\kyty_trace_queues.txt'
Start-Sleep 30
Remove-Item $t -ErrorAction SilentlyContinue
New-Item -ItemType File -Path C:\Dev\kyty_trace_on -Force | Out-Null
Start-Sleep 30
Remove-Item C:\Dev\kyty_trace_on -ErrorAction SilentlyContinue
Start-Sleep 4
Copy-Item $t "$tools\trace_qtrace.txt" -Force
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_qtrace_full.txt" -Force
