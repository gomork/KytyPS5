# Thread split stage 3c: sync downloads for game faults hand the renderer over (run-time switch
# kyty_threadsplit_pause_dl), in strict turns with conflict ordering and the census hand-over ON; 5 off/on
# rounds of 16 s. Start-up switches must exist before the boot.
$ov = 'C:\Dev\kyty_threadsplit_overlap'
$ps = 'C:\Dev\kyty_threadsplit_pause'
$f  = 'C:\Dev\kyty_threadsplit_pause_dl'
$m  = 'C:\Dev\kyty_tools\ab_marks_split.txt'
New-Item -ItemType File -Path $ov -Force | Out-Null
New-Item -ItemType File -Path $ps -Force | Out-Null
Start-Sleep 8
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $f -Rounds 5 -Seconds 16 -Out $m
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 8
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "split_pausedl_on" | Out-Null
Remove-Item $f, $ps, $ov -ErrorAction SilentlyContinue
Start-Sleep 3
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_splitpausedl.txt -Force
