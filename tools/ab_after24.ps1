# Stable depth attachment layout (file kyty_depthlayout_on present = on): screenshot with it on, then 2 timed
# off/on rounds. Ends with it off; keeps the log and the marks.
$f = 'C:\Dev\kyty_depthlayout_on'
$m = 'C:\Dev\kyty_tools\ab_marks_depthlayout.txt'
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 10
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "depthlayout_on" | Out-Null
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $f -Rounds 2 -Seconds 22 -Out $m
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 3
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_depthlayout.txt -Force
