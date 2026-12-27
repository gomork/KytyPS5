# Game write faults (measure only): file kyty_diag_writefaults for 36 s in gameplay; keeps the log.
$f = 'C:\Dev\kyty_diag_writefaults'
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 36
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 4
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_writefaults.txt -Force
