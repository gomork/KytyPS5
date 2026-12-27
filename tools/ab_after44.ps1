# Thread split C1 + B part 2: the walker's downloads hand the renderer over in the middle of a draw or dispatch
# (run-time switch kyty_threadsplit_pause_walk), in strict turns with conflict ordering, the census hand-over and
# the fault-download hand-over ON; 5 off/on rounds of 16 s. Start-up switches must exist before the boot.
$ov = 'C:\Dev\kyty_threadsplit_overlap'
$ps = 'C:\Dev\kyty_threadsplit_pause'
$dl = 'C:\Dev\kyty_threadsplit_pause_dl'
$f  = 'C:\Dev\kyty_threadsplit_pause_walk'
$m  = 'C:\Dev\kyty_tools\ab_marks_split.txt'
New-Item -ItemType File -Path $ov -Force | Out-Null
New-Item -ItemType File -Path $ps -Force | Out-Null
New-Item -ItemType File -Path $dl -Force | Out-Null
Start-Sleep 8
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $f -Rounds 5 -Seconds 16 -Out $m
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 8
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "split_pausewalk_on" | Out-Null
Remove-Item $f, $dl, $ps, $ov -ErrorAction SilentlyContinue
Start-Sleep 3
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_splitpausewalk.txt -Force
