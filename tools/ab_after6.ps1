# Same-session A/B of the walk-only draw look-ahead (file present = on).
& C:\Dev\kyty_tools\ab_toggle.ps1 -File C:\Dev\kyty_drawprewalk_on -Rounds 3 -Seconds 30 -Out C:\Dev\kyty_tools\ab_marks_prewalk.txt
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_pw1_ab.txt -Force
