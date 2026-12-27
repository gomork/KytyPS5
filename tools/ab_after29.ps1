# Second host queue with a timeline per queue (files kyty_queue2_on + kyty_queue2_lanes), order unchanged:
# on for 30 s with a screenshot, then 2 timed off/on rounds of kyty_queue2_on (lanes file stays). Ends with both off.
$q = 'C:\Dev\kyty_queue2_on'
$l = 'C:\Dev\kyty_queue2_lanes'
$m = 'C:\Dev\kyty_tools\ab_marks_lanes.txt'
New-Item -ItemType File -Path $l -Force | Out-Null
New-Item -ItemType File -Path $q -Force | Out-Null
Start-Sleep 30
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "lanes_on" | Out-Null
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $q -Rounds 2 -Seconds 22 -Out $m
Remove-Item $q -ErrorAction SilentlyContinue
Remove-Item $l -ErrorAction SilentlyContinue
Start-Sleep 3
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_lanes.txt -Force
