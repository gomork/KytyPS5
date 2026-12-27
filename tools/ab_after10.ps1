# GPU timers on for 40 s in gameplay (they cost fps, so only here), then off; keeps the log.
$f = 'C:\Dev\kyty_gpu_timers_on'
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 44
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 4
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_gput_ab.txt -Force
