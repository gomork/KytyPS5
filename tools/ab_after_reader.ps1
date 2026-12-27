# 25 s of gameplay with the no-wait census on (so the walker readers wait as they do without the census wait),
# for the reader diagnostics (KYTY_DIAG_READER). Usage: as bench_exe.ps1 -After.
New-Item -ItemType File -Path C:\Dev\kyty_splitnowait_on -Force | Out-Null
Start-Sleep 25
Remove-Item C:\Dev\kyty_splitnowait_on -ErrorAction SilentlyContinue
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_reader.txt -Force
