# Records the per-submission trace of the GPU thread for 40 s of gameplay (file kyty_trace_on), then keeps it.
$t = 'C:\Dev\kyty_trace_queues.txt'
Remove-Item $t -ErrorAction SilentlyContinue
New-Item -ItemType File -Path C:\Dev\kyty_trace_on -Force | Out-Null
Start-Sleep 42
Remove-Item C:\Dev\kyty_trace_on -ErrorAction SilentlyContinue
Start-Sleep 3
Copy-Item $t C:\Dev\kyty_tools\trace_queues_2.txt -Force
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_trace2.txt -Force
