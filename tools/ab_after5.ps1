# Same-session check of the walker's clean-read path: screenshots on/off/on, then the timed A/B.
& C:\Dev\kyty_tools\ab_shots.ps1 -File C:\Dev\kyty_slowloadclean_off -Tag clean
Copy-Item C:\Dev\kyty_tools\ab_marks_links.txt C:\Dev\kyty_tools\ab_marks_clean.txt -Force
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_slow1_ab.txt -Force
