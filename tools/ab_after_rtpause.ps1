# By-address programs on/off inside one boot (file C:\Dev\kyty_rtbuf_pause present = the plain programs run):
# 40 s for the by-address programs to be learned and compiled, then A B B A three times (12 s each).
# Usage: as bench_exe.ps1 -After. Marks: ab_marks_rtpause.txt (absent = by address, present = plain).
$tools = 'C:\Dev\kyty_tools'
Remove-Item C:\Dev\kyty_rtbuf_pause -ErrorAction SilentlyContinue
Start-Sleep 40
& "$tools\ab_abba.ps1" -File C:\Dev\kyty_rtbuf_pause -Seconds 12 -Cycles 3 -Out "$tools\ab_marks_rtpause.txt"
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_rtpause_ab_full.txt" -Force
