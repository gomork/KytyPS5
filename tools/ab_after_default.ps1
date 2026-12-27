# 12-24: the DEFAULT build (pipeline + chain dispatches side by side on without any file). One gameplay boot:
# 65 s as it is, a screenshot, then the opt-out file C:\Dev\kyty_chainpar_off toggled A B B A three times
# (absent = default = side by side; present = off), a screenshot with the default again.
# Usage: as bench_exe.ps1 -After. Marks: ab_marks_default.txt.
$tools = 'C:\Dev\kyty_tools'
Start-Sleep 65
& "$tools\kyty_input.ps1" -WaitMs 100 -Name default_on | Out-Null
& "$tools\ab_abba.ps1" -File C:\Dev\kyty_chainpar_off -Seconds 12 -Cycles 3 -Out "$tools\ab_marks_default.txt"
Start-Sleep 5
& "$tools\kyty_input.ps1" -WaitMs 100 -Name default_on_end | Out-Null
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_default_ab_full.txt" -Force
