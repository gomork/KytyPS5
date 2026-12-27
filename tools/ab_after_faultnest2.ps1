# Alternating same-session A/B of the fault nesting (file C:\Dev\kyty_faultnest_off present = off): 4 rounds x 12 s.
# Usage: as bench_exe.ps1 -After. Marks: C:\Dev\kyty_tools\ab_marks_faultnest.txt (absent = on, present = off).
& C:\Dev\kyty_tools\ab_toggle.ps1 -File C:\Dev\kyty_faultnest_off -Rounds 4 -Seconds 12 -Out C:\Dev\kyty_tools\ab_marks_faultnest.txt
Remove-Item C:\Dev\kyty_faultnest_off -ErrorAction SilentlyContinue
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_faultnest_ab2.txt -Force
