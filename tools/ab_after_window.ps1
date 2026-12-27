# No-wait loads on/off inside one boot (file C:\Dev\kyty_window_nowait_on present = the loads that form a V# of a
# by-address buffer do not wait): 60 s for the by-address programs and the bounds to be learned, then A B B A
# three times (12 s each). Usage: as bench_exe.ps1 -After. Marks: ab_marks_window.txt (absent = waits, present =
# no waits).
$tools = 'C:\Dev\kyty_tools'
New-Item -ItemType File -Path C:\Dev\kyty_window_nowait_on -Force | Out-Null
Start-Sleep 60
& "$tools\ab_abba.ps1" -File C:\Dev\kyty_window_nowait_on -Seconds 12 -Cycles 3 -Out "$tools\ab_marks_window.txt"
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_window_ab_full.txt" -Force
