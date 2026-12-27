# 12-24: hot reads (BufferCache::ReadHot). One gameplay boot: 30 s as it is, a screenshot, then the file
# C:\Dev\kyty_hotreads_on toggled A B B A three times (absent = downloads as before, present = hot reads), a
# screenshot. Usage: as bench_exe.ps1 -After. Marks: ab_marks_hot.txt.
$tools = 'C:\Dev\kyty_tools'
Start-Sleep 30
& "$tools\kyty_input.ps1" -WaitMs 100 -Name hot_ab | Out-Null
& "$tools\ab_abba.ps1" -File C:\Dev\kyty_hotreads_on -Seconds 12 -Cycles 3 -Out "$tools\ab_marks_hot.txt"
Start-Sleep 5
& "$tools\kyty_input.ps1" -WaitMs 100 -Name hot_ab_end | Out-Null
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_hot_ab_full.txt" -Force
