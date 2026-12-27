# Storage barriers left out inside a render pass (file kyty_storagepass_on) together with the stable depth layout
# (kyty_depthlayout_on): screenshot with both on, then 2 timed off/on rounds of the storage switch with the depth
# switch on throughout. Ends with both off; keeps the log and the marks.
$d = 'C:\Dev\kyty_depthlayout_on'
$f = 'C:\Dev\kyty_storagepass_on'
$m = 'C:\Dev\kyty_tools\ab_marks_storagepass.txt'
New-Item -ItemType File -Path $d -Force | Out-Null
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 10
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "storagepass_on" | Out-Null
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $f -Rounds 2 -Seconds 22 -Out $m
Remove-Item $f -ErrorAction SilentlyContinue
Remove-Item $d -ErrorAction SilentlyContinue
Start-Sleep 3
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_storagepass.txt -Force
