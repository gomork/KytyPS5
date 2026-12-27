# 12-24: walker loads answered from the buffers' mapping (BufferCache::ReadDirect; start-up file
# C:\Dev\kyty_mappedbuffers_on). One gameplay boot: 30 s as it is, a screenshot, then the pause file
# C:\Dev\kyty_directread_pause toggled A B B A three times (absent = direct reads, present = downloads as before),
# a screenshot. Usage: as bench_exe.ps1 -After. Marks: ab_marks_direct.txt.
$tools = 'C:\Dev\kyty_tools'
Start-Sleep 30
& "$tools\kyty_input.ps1" -WaitMs 100 -Name direct_on | Out-Null
& "$tools\ab_abba.ps1" -File C:\Dev\kyty_directread_pause -Seconds 12 -Cycles 3 -Out "$tools\ab_marks_direct.txt"
Start-Sleep 5
& "$tools\kyty_input.ps1" -WaitMs 100 -Name direct_on_end | Out-Null
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_direct_ab_full.txt" -Force
