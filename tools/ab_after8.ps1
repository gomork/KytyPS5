# Same-session A/B of "compute queue first" (file present = on): screenshots off/on/off, then timed rounds.
$f = 'C:\Dev\kyty_computefirst_on'
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 5
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "cfirst_off1" | Out-Null
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 10
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "cfirst_on" | Out-Null
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 8
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "cfirst_off2" | Out-Null
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $f -Rounds 3 -Seconds 30 -Out C:\Dev\kyty_tools\ab_marks_cfirst.txt
Remove-Item $f -ErrorAction SilentlyContinue
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_cf1_ab.txt -Force
