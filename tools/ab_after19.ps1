# Empty submissions left out (file kyty_skipempty_on present = on): screenshot with it on, 2 timed off/on rounds,
# then the end-stamp experiment (kyty_endstamp_top) for 8 s with the switch off. Ends with both off; keeps the log.
$f = 'C:\Dev\kyty_skipempty_on'
$r = 'C:\Dev\kyty_queue2_reasons'
New-Item -ItemType File -Path $r -Force | Out-Null
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 10
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "skipempty_on" | Out-Null
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $f -Rounds 2 -Seconds 22 -Out C:\Dev\kyty_tools\ab_marks_skipempty.txt
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 4
$s = 'C:\Dev\kyty_endstamp_top'
Add-Content -Path C:\Dev\kyty_tools\ab_marks_skipempty.txt -Value "stamp $((Get-Item C:\Dev\kyty_play.txt).Length)" -Encoding ascii
New-Item -ItemType File -Path $s -Force | Out-Null
Start-Sleep 10
Remove-Item $s -ErrorAction SilentlyContinue
Remove-Item $r -ErrorAction SilentlyContinue
Start-Sleep 4
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_skipempty.txt -Force
Copy-Item C:\Dev\kyty_tools\ab_marks_skipempty.txt C:\Dev\kyty_tools\ab_marks_skipempty_last.txt -Force
