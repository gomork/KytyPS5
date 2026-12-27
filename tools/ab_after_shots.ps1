# 12-25: picture check of a run-time switch file ($env:KYTY_AB_SWITCH) early in gameplay (before the idle player is
# shot): after 12 s a screenshot without it, then with it after 6 s and 12 s, then without it again after 6 s.
# Usage: as bench_exe.ps1 -After. Screenshots: _diag_screens\shots_<off1|on1|on2|off2>_*.png.
$tools = 'C:\Dev\kyty_tools'
$file = $env:KYTY_AB_SWITCH
if (-not $file) { return }
Start-Sleep 12
& "$tools\kyty_input.ps1" -WaitMs 100 -Name shots_off1 | Out-Null
New-Item -ItemType File -Path $file -Force | Out-Null
Start-Sleep 6
& "$tools\kyty_input.ps1" -WaitMs 100 -Name shots_on1 | Out-Null
Start-Sleep 6
& "$tools\kyty_input.ps1" -WaitMs 100 -Name shots_on2 | Out-Null
Remove-Item $file -ErrorAction SilentlyContinue
Start-Sleep 6
& "$tools\kyty_input.ps1" -WaitMs 100 -Name shots_off2 | Out-Null
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_shots_full.txt" -Force
