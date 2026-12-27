# Same-session A/B of replay-by-level (file present = off): screenshots on/off/on, then 3 timed rounds.
$f = 'C:\Dev\kyty_computedefer_off'
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 5
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "defer_on1" | Out-Null
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 9
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "defer_off" | Out-Null
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 9
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "defer_on2" | Out-Null
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $f -Rounds 3 -Seconds 30 -Out C:\Dev\kyty_tools\ab_marks_defer.txt
Remove-Item $f -ErrorAction SilentlyContinue
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_defer_ab.txt -Force
