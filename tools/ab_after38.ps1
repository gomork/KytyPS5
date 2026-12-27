# Thread split stage 2a: turns between packets (run-time switch kyty_threadsplit_packets), 3 off/on rounds of 16 s.
# The start-up switch kyty_threadsplit_on must exist BEFORE the boot (the caller creates and removes it).
$f = 'C:\Dev\kyty_threadsplit_packets'
$m = 'C:\Dev\kyty_tools\ab_marks_split.txt'
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $f -Rounds 3 -Seconds 16 -Out $m
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 6
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "split_packets_on" | Out-Null
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 3
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_splitpackets.txt -Force
