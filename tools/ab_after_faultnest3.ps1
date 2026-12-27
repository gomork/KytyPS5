# A B B A of the fault nesting (file C:\Dev\kyty_faultnest_off present = off), 2 cycles x 4 x 10 s.
# Usage: as bench_exe.ps1 -After. Marks: C:\Dev\kyty_tools\ab_marks_faultnest.txt (absent = on, present = off).
& C:\Dev\kyty_tools\ab_abba.ps1 -File C:\Dev\kyty_faultnest_off -Seconds 10 -Cycles 2 -Out C:\Dev\kyty_tools\ab_marks_faultnest.txt
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_faultnest_ab3.txt -Force
