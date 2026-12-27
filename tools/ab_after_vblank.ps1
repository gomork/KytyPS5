# 12-25: virtual vblank four times as often ([diag] file C:\Dev\kyty_vblank_x4). One gameplay boot: 30 s as it is,
# then the file toggled A B B A three times (absent = 60 Hz, present = 240 Hz). Usage: as bench_exe.ps1 -After.
# Marks: ab_marks_vblank.txt; log: bench_log_vblank_ab_full.txt.
$tools = 'C:\Dev\kyty_tools'
Start-Sleep 30
& "$tools\ab_abba.ps1" -File C:\Dev\kyty_vblank_x4 -Seconds 12 -Cycles 3 -Out "$tools\ab_marks_vblank.txt"
Remove-Item C:\Dev\kyty_vblank_x4 -ErrorAction SilentlyContinue
& "$tools\kyty_input.ps1" -WaitMs 100 -Name vblank_ab_end | Out-Null
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_vblank_ab_full.txt" -Force
