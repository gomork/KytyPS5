# Second host queue, stage 1 (file present = on): screenshots off/on/off, then 2 timed rounds; ends with it off.
$f = 'C:\Dev\kyty_queue2_on'
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 4
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "queue2_off1" | Out-Null
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 10
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "queue2_on" | Out-Null
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 8
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "queue2_off2" | Out-Null
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $f -Rounds 2 -Seconds 25 -Out C:\Dev\kyty_tools\ab_marks_queue2.txt
Remove-Item $f -ErrorAction SilentlyContinue
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_queue2_ab.txt -Force
