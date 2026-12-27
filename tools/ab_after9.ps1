# Same-session A/B of the queue yield (file present = off): screenshots on/off/on, then timed rounds.
$f = 'C:\Dev\kyty_queueyield_off'
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 5
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "yield_on1" | Out-Null
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 10
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "yield_off" | Out-Null
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 10
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "yield_on2" | Out-Null
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $f -Rounds 3 -Seconds 30 -Out C:\Dev\kyty_tools\ab_marks_yield.txt
Remove-Item $f -ErrorAction SilentlyContinue
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_yield_ab.txt -Force
