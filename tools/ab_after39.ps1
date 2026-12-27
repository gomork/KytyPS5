# Thread split: recorders ordered by conflict (run-time switch kyty_threadsplit_overlap) with packet turns on,
# 3 off/on rounds of 16 s. The start-up switches (_on, _streams, _reserve) must exist BEFORE the boot.
$pk = 'C:\Dev\kyty_threadsplit_packets'
$f  = 'C:\Dev\kyty_threadsplit_overlap'
$m  = 'C:\Dev\kyty_tools\ab_marks_split.txt'
New-Item -ItemType File -Path $pk -Force | Out-Null
Start-Sleep 6
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $f -Rounds 3 -Seconds 16 -Out $m
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 8
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "split_overlap_on" | Out-Null
Remove-Item $f -ErrorAction SilentlyContinue
Remove-Item $pk -ErrorAction SilentlyContinue
Start-Sleep 3
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_splitoverlap.txt -Force
