# Chain dispatches side by side, smoke test inside one gameplay boot: 60 s for the by-address programs and the
# bounds with the no-wait switch present, then the chainpar switch (file C:\Dev\kyty_chainpar_on), 45 s for the
# programs that read their flat DWORDs by address to be asked for and built, then a dispatch trace
# (C:\Dev\kyty_dispatch_seq0.txt) and 30 s more. Usage: as bench_exe.ps1 -After.
$tools = 'C:\Dev\kyty_tools'
Remove-Item C:\Dev\kyty_dispatch_seq0.txt, C:\Dev\kyty_dispatch_seq1.txt -ErrorAction SilentlyContinue
New-Item -ItemType File -Path C:\Dev\kyty_window_nowait_on -Force | Out-Null
Start-Sleep 60
New-Item -ItemType File -Path C:\Dev\kyty_chainpar_on -Force | Out-Null
Start-Sleep 45
New-Item -ItemType File -Path C:\Dev\kyty_dispatch_seq_on -Force | Out-Null
Start-Sleep 10
Remove-Item C:\Dev\kyty_dispatch_seq_on -ErrorAction SilentlyContinue
Start-Sleep 30
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_chainpar_full.txt" -Force
