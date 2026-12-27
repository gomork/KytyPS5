# 12-24: a title scene with Logan (>= 60 material functions): screenshots at once and after 15 / 30 / 45 s.
# Usage: as bench_exe.ps1 -After.
$tools = 'C:\Dev\kyty_tools'
Remove-Item "$tools\sweep_nologan.txt" -ErrorAction SilentlyContinue
$last = Select-String -Path C:\Dev\kyty_play.txt -Pattern '(\d+) distinct targets' | Select-Object -Last 1
$count = if ($last) { [int]$last.Matches[0].Groups[1].Value } else { 0 }
$min, $max = 60, 100000
if (Test-Path "$tools\shots_cfg.txt") { $min, $max = (Get-Content "$tools\shots_cfg.txt" -First 1) -split ' ' | ForEach-Object { [int]$_ } }
if ($count -lt $min -or $count -gt $max) { Set-Content -Path "$tools\sweep_nologan.txt" -Value $count -Encoding ascii; return }
& "$tools\kyty_input.ps1" -WaitMs 100 -Name 'sweep_000_first' | Out-Null
foreach ($i in 1..3) { Start-Sleep 15; & "$tools\kyty_input.ps1" -WaitMs 100 -Name ("sweep_{0:d3}_later" -f $i) | Out-Null }
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_sweep_full.txt" -Force
Set-Content -Path "$tools\sweep_targets.txt" -Value 'shots' -Encoding ascii
