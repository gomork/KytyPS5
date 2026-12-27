# Dispatch sequence traces inside one gameplay boot: 60 s for the by-address programs and the bounds to be learned
# with the no-wait switch present, then trace 0 (no waits; 60000 events -> C:\Dev\kyty_dispatch_seq0.txt), then the
# no-wait switch is removed, 15 s to settle, trace 1 (the chain waits). Usage: as bench_exe.ps1 -After.
$tools = 'C:\Dev\kyty_tools'
Remove-Item C:\Dev\kyty_dispatch_seq0.txt, C:\Dev\kyty_dispatch_seq1.txt -ErrorAction SilentlyContinue
New-Item -ItemType File -Path C:\Dev\kyty_window_nowait_on -Force | Out-Null
Start-Sleep 60
New-Item -ItemType File -Path C:\Dev\kyty_dispatch_seq_on -Force | Out-Null
Start-Sleep 10
Remove-Item C:\Dev\kyty_dispatch_seq_on -ErrorAction SilentlyContinue
Remove-Item C:\Dev\kyty_window_nowait_on -ErrorAction SilentlyContinue
Start-Sleep 15
New-Item -ItemType File -Path C:\Dev\kyty_dispatch_seq_on -Force | Out-Null
Start-Sleep 10
Remove-Item C:\Dev\kyty_dispatch_seq_on -ErrorAction SilentlyContinue
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_seq_full.txt" -Force
