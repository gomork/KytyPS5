# Measure-only: collect every kind of other work per compute command buffer for 30 s (file kyty_queue2_reasons).
$f = 'C:\Dev\kyty_queue2_reasons'
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 30
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 4
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_q2reasons.txt -Force
