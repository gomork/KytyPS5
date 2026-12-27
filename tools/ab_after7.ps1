# Same-session check of the walker's known-fill path: screenshots on/off/on, then the timed A/B
# (file present = off = check mode: known values are compared with the synchronized ones).
& C:\Dev\kyty_tools\ab_shots.ps1 -File C:\Dev\kyty_knownfills_off -Tag known
Copy-Item C:\Dev\kyty_tools\ab_marks_links.txt C:\Dev\kyty_tools\ab_marks_known.txt -Force
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_kf1_ab.txt -Force
