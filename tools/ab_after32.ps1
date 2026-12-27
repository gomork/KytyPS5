# Real overlap, both directions (files kyty_queue2_on + kyty_queue2_lanes + kyty_queue2_overlap): all on for 20 s
# with a screenshot, then 5 timed off/on rounds of kyty_queue2_overlap of 16 s each. Ends with all off.
$q = 'C:\Dev\kyty_queue2_on'
$l = 'C:\Dev\kyty_queue2_lanes'
$o = 'C:\Dev\kyty_queue2_overlap'
$m = 'C:\Dev\kyty_tools\ab_marks_overlap.txt'
New-Item -ItemType File -Path $l -Force | Out-Null
New-Item -ItemType File -Path $q -Force | Out-Null
New-Item -ItemType File -Path $o -Force | Out-Null
Start-Sleep 20
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "overlap2_on" | Out-Null
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $o -Rounds 5 -Seconds 16 -Out $m
Remove-Item $o -ErrorAction SilentlyContinue
Remove-Item $q -ErrorAction SilentlyContinue
Remove-Item $l -ErrorAction SilentlyContinue
Start-Sleep 3
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_overlapreal.txt -Force
