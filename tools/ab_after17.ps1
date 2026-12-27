# Second host queue, stage 1: switch on at the title for 30 s (file kyty_queue2_on), then off; keeps the log.
$f = 'C:\Dev\kyty_queue2_on'
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 30
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "queue2_on30" | Out-Null
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 12
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_queue2_ab.txt -Force
