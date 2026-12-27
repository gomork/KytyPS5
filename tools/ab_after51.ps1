# Census without waiting (experiment, run-time switch C:/Dev/kyty_splitnowait_on): 4 off/on rounds of 16 s,
# a screenshot in each state at the end, then the per-state report. For bench_exe.ps1 -After (title or game).
$f = 'C:\Dev\kyty_splitnowait_on'
$m = 'C:\Dev\kyty_tools\ab_marks_nowait.txt'
try {
    & C:\Dev\kyty_tools\ab_toggle.ps1 -File $f -Rounds 4 -Seconds 16 -Out $m
    Start-Sleep 5
    & C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "nowait_off" | Out-Null
    New-Item -ItemType File -Path $f -Force | Out-Null
    Start-Sleep 8
    & C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "nowait_on" | Out-Null
} finally {
    Remove-Item $f -ErrorAction SilentlyContinue
}
Start-Sleep 3
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_nowait.txt -Force
python C:\Dev\kyty_tools\absplit_nowait.py C:\Dev\kyty_tools\bench_log_nowait.txt $m
