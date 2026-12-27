# 12-24: walker loads synchronized by one readback batch (BufferCache::SyncByReadback), on by default. One gameplay
# boot: 30 s as it is, a screenshot, then the opt-out file C:\Dev\kyty_readbacksync_off toggled A B B A three times
# (absent = on, present = off), a screenshot. Usage: as bench_exe.ps1 -After. Marks: ab_marks_rbsync.txt.
$tools = 'C:\Dev\kyty_tools'
Start-Sleep 30
& "$tools\kyty_input.ps1" -WaitMs 100 -Name rbsync_on | Out-Null
& "$tools\ab_abba.ps1" -File C:\Dev\kyty_readbacksync_off -Seconds 12 -Cycles 3 -Out "$tools\ab_marks_rbsync.txt"
Start-Sleep 5
& "$tools\kyty_input.ps1" -WaitMs 100 -Name rbsync_on_end | Out-Null
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_rbsync_ab_full.txt" -Force
