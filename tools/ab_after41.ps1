# Thread split stage 3b in STRICT turns (no packet turns): conflict ordering on, the census-wait hand-over
# (kyty_threadsplit_pause) toggled, 5 off/on rounds of 16 s. Start-up switches must exist before the boot.
$ov = 'C:\Dev\kyty_threadsplit_overlap'
$f  = 'C:\Dev\kyty_threadsplit_pause'
$m  = 'C:\Dev\kyty_tools\ab_marks_split.txt'
New-Item -ItemType File -Path $ov -Force | Out-Null
Start-Sleep 8
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $f -Rounds 5 -Seconds 16 -Out $m
Remove-Item $f, $ov -ErrorAction SilentlyContinue
Start-Sleep 3
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_splitpause.txt -Force
