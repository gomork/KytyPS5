# Thread split stage 3b: the renderer handed over during the census wait (run-time switch kyty_threadsplit_pause),
# with packet turns and conflict ordering on; 3 off/on rounds of 16 s. Start-up switches must exist before the boot.
$pk = 'C:\Dev\kyty_threadsplit_packets'
$ov = 'C:\Dev\kyty_threadsplit_overlap'
$f  = 'C:\Dev\kyty_threadsplit_pause'
$m  = 'C:\Dev\kyty_tools\ab_marks_split.txt'
New-Item -ItemType File -Path $pk -Force | Out-Null
New-Item -ItemType File -Path $ov -Force | Out-Null
Start-Sleep 8
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $f -Rounds 3 -Seconds 16 -Out $m
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 8
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "split_pause_on" | Out-Null
Remove-Item $f, $ov, $pk -ErrorAction SilentlyContinue
Start-Sleep 3
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_splitpause.txt -Force
