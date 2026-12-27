# Same-session A/B of the compute batching WITHOUT GPU timers (file present = off): 3 rounds of 30 s.
& C:\Dev\kyty_tools\ab_toggle.ps1 -File C:\Dev\kyty_computebatch_off -Rounds 3 -Seconds 30 -Out C:\Dev\kyty_tools\ab_marks_batch2.txt
Remove-Item C:\Dev\kyty_computebatch_off -ErrorAction SilentlyContinue
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "batch2_on" | Out-Null
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_batch2_ab.txt -Force
