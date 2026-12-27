# GPU timers on for 36 s in gameplay (file kyty_gpu_timers_on): compute kinds and draws by pixel shader.
$f = 'C:\Dev\kyty_gpu_timers_on'
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 36
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 4
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_drawtime.txt -Force
