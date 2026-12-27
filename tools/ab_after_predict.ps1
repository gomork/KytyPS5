# Guarded prediction (file C:\Dev\kyty_predict_off present = off): 25 s for the sites to be learned, then A B B A
# twice (10 s each), then a 44 s sync trace with it on. Usage: as bench_exe.ps1 -After.
# Marks: C:\Dev\kyty_tools\ab_marks_predict.txt (absent = on, present = off).
$tools = 'C:\Dev\kyty_tools'
Remove-Item C:\Dev\kyty_predict_off -ErrorAction SilentlyContinue
Start-Sleep 25
& "$tools\ab_abba.ps1" -File C:\Dev\kyty_predict_off -Seconds 10 -Cycles 2 -Out "$tools\ab_marks_predict.txt"
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_predict_ab.txt" -Force
Start-Sleep 4
& "$tools\kyty_input.ps1" -WaitMs 100 -Name "predict_on" | Out-Null
Remove-Item C:\Dev\kyty_trace_sync.txt -ErrorAction SilentlyContinue
New-Item -ItemType File -Path C:\Dev\kyty_trace_sync_on -Force | Out-Null
Start-Sleep 44
Remove-Item C:\Dev\kyty_trace_sync_on -ErrorAction SilentlyContinue
Start-Sleep 5
Copy-Item C:\Dev\kyty_trace_sync.txt "$tools\trace_sync_predict_on.txt" -Force
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_predict_ab_full.txt" -Force
