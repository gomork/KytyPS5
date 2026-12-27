# 12-25: generic same-boot A/B of a run-time switch file ($env:KYTY_AB_SWITCH = its path). Gameplay: 30 s as it is,
# then the file toggled A B B A three times (absent / present, 12 s each), a screenshot with it present.
# Usage: as bench_exe.ps1 -After. Marks: ab_marks_switch.txt; log: bench_log_switch_ab_full.txt.
$tools = 'C:\Dev\kyty_tools'
$file = $env:KYTY_AB_SWITCH
if (-not $file) { return }
# 12-26: $env:KYTY_AB_REMOVE = a switch file to remove first (e.g. a pause that was only wanted while loading).
if ($env:KYTY_AB_REMOVE) { Remove-Item $env:KYTY_AB_REMOVE -ErrorAction SilentlyContinue }
Start-Sleep 30
& "$tools\kyty_input.ps1" -WaitMs 100 -Name switch_ab_off | Out-Null
& "$tools\ab_abba.ps1" -File $file -Seconds 12 -Cycles 3 -Out "$tools\ab_marks_switch.txt"
New-Item -ItemType File -Path $file -Force | Out-Null
Start-Sleep 8
& "$tools\kyty_input.ps1" -WaitMs 100 -Name switch_ab_on | Out-Null
Remove-Item $file -ErrorAction SilentlyContinue
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_switch_ab_full.txt" -Force
