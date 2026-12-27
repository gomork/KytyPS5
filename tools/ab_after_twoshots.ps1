# 12-25: two screenshots early in gameplay (12 s and 24 s after the measurement), then the log is kept.
# Usage: as bench_exe.ps1 -After. Screenshots: _diag_screens\two_a_*.png / two_b_*.png; log bench_log_twoshots_full.txt.
$tools = 'C:\Dev\kyty_tools'
Start-Sleep 12
& "$tools\kyty_input.ps1" -WaitMs 100 -Name two_a | Out-Null
Start-Sleep 12
& "$tools\kyty_input.ps1" -WaitMs 100 -Name two_b | Out-Null
Start-Sleep 20
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_twoshots_full.txt" -Force
