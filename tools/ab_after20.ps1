# Gameplay: empty submissions left out (file kyty_skipempty_on), 2 timed off/on rounds with a screenshot in the
# on state; then a GPU-speed check: max GPU clock 2850 -> 1900 MHz for 25 s -> 2850 (always restored).
$f = 'C:\Dev\kyty_skipempty_on'
$m = 'C:\Dev\kyty_tools\ab_marks_skipempty.txt'
$log = 'C:\Dev\kyty_play.txt'
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $f -Rounds 2 -Seconds 24 -Out $m
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 6
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "skipempty_game_on" | Out-Null
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 5
try {
    Add-Content -Path $m -Value "clock2850 $((Get-Item $log).Length)" -Encoding ascii
    Start-Sleep 16
    Add-Content -Path $m -Value "end $((Get-Item $log).Length)" -Encoding ascii
    & C:\Dev\kyty_tools\gpuclock\gpuclock.exe set 1900 | Out-Null
    Start-Sleep 4
    Add-Content -Path $m -Value "clock1900 $((Get-Item $log).Length)" -Encoding ascii
    Start-Sleep 24
    Add-Content -Path $m -Value "end $((Get-Item $log).Length)" -Encoding ascii
} finally {
    & C:\Dev\kyty_tools\gpuclock\gpuclock.exe set 2850 | Out-Null
}
Start-Sleep 4
Add-Content -Path $m -Value "clock2850 $((Get-Item $log).Length)" -Encoding ascii
Start-Sleep 16
Add-Content -Path $m -Value "end $((Get-Item $log).Length)" -Encoding ascii
Copy-Item $log C:\Dev\kyty_tools\bench_log_skipempty.txt -Force
Copy-Item $m C:\Dev\kyty_tools\ab_marks_skipempty_last.txt -Force
& C:\Dev\kyty_tools\gpuclock\gpuclock.exe get
