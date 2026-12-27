# 12-25: walker window batch (BufferCache::FinishWalkerBatch). One gameplay boot: 30 s as it is, a screenshot, then the
# file C:\Dev\kyty_windowbatch_on toggled A B B A three times (absent = one round trip per window, present = batch),
# then 8 s with the file present and a screenshot with it on. Usage: as bench_exe.ps1 -After. Marks: ab_marks_wbatch.txt.
$tools = 'C:\Dev\kyty_tools'
Start-Sleep 30
& "$tools\kyty_input.ps1" -WaitMs 100 -Name wbatch_ab_off | Out-Null
& "$tools\ab_abba.ps1" -File C:\Dev\kyty_windowbatch_on -Seconds 12 -Cycles 3 -Out "$tools\ab_marks_wbatch.txt"
New-Item -ItemType File -Path C:\Dev\kyty_windowbatch_on -Force | Out-Null
Start-Sleep 8
& "$tools\kyty_input.ps1" -WaitMs 100 -Name wbatch_ab_on | Out-Null
Remove-Item C:\Dev\kyty_windowbatch_on -ErrorAction SilentlyContinue
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_wbatch_ab_full.txt" -Force
