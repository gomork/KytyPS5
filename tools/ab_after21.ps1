# Gameplay with empty submissions left out by default: one timed round with the off file present, for a third
# A/B data point (file kyty_skipempty_off; "absent" = on here). Keeps the log.
$f = 'C:\Dev\kyty_skipempty_off'
$m = 'C:\Dev\kyty_tools\ab_marks_skipoff.txt'
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $f -Rounds 2 -Seconds 22 -Out $m
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 5
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "skipempty_default" | Out-Null
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_skipoff.txt -Force
