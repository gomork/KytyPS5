# A B B A of the census without waiting (file C:\Dev\kyty_splitnowait_on present = ON; absent = the census is
# waited for), 2 cycles x 4 x 10 s, then a 44 s sync trace with it on.
# Usage: as bench_exe.ps1 -After. Marks: C:\Dev\kyty_tools\ab_marks_nowait.txt (absent = off, present = on).
$tools = 'C:\Dev\kyty_tools'
$f     = 'C:\Dev\kyty_splitnowait_on'
& "$tools\ab_abba.ps1" -File $f -Seconds 10 -Cycles 2 -Out "$tools\ab_marks_nowait.txt"
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_nowait_ab.txt" -Force
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 4
& "$tools\kyty_input.ps1" -WaitMs 100 -Name "nowait_on" | Out-Null
Remove-Item C:\Dev\kyty_trace_sync.txt -ErrorAction SilentlyContinue
New-Item -ItemType File -Path C:\Dev\kyty_trace_sync_on -Force | Out-Null
Start-Sleep 44
Remove-Item C:\Dev\kyty_trace_sync_on -ErrorAction SilentlyContinue
Start-Sleep 5
Copy-Item C:\Dev\kyty_trace_sync.txt "$tools\trace_sync_nowait_on.txt" -Force
Remove-Item $f -ErrorAction SilentlyContinue
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_nowait_ab_full.txt" -Force
