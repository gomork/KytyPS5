# Thread split: the compute thread gives way to the graphics thread between its packets (run-time switch
# kyty_threadsplit_prio), with conflict ordering and all hand-overs ON; 5 off/on rounds of 16 s.
$on = 'C:\Dev\kyty_threadsplit_overlap', 'C:\Dev\kyty_threadsplit_pause', 'C:\Dev\kyty_threadsplit_pause_dl', 'C:\Dev\kyty_threadsplit_pause_walk'
$f  = 'C:\Dev\kyty_threadsplit_prio'
$m  = 'C:\Dev\kyty_tools\ab_marks_split.txt'
foreach ($x in $on) { New-Item -ItemType File -Path $x -Force | Out-Null }
Start-Sleep 8
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $f -Rounds 5 -Seconds 16 -Out $m
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 8
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "split_prio_on" | Out-Null
Remove-Item $f -ErrorAction SilentlyContinue
Remove-Item $on -ErrorAction SilentlyContinue
Start-Sleep 3
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_splitprio.txt -Force
