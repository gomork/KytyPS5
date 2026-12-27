# Records a sync trace (C:\Dev\kyty_trace_sync.txt) for 40 s of gameplay. Usage: as bench_exe.ps1 -After.
Remove-Item C:\Dev\kyty_trace_sync.txt -ErrorAction SilentlyContinue
New-Item -ItemType File -Path C:\Dev\kyty_trace_sync_on -Force | Out-Null
Start-Sleep 44
Remove-Item C:\Dev\kyty_trace_sync_on -ErrorAction SilentlyContinue
Start-Sleep 5   # the trace file closes at the next 2 s report
