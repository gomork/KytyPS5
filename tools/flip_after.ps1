# 12-25: a title scene where Logan wears the tank top (its pixel shader is in the log): drop the shirt, then a
# screenshot every 4 s for 110 s, to time the moment the uncovered back turns dark against the [psdump] lines.
# Usage: as bench_exe.ps1 -After (run_sweep.ps1 -After ... -Env 'KYTY_DIAG_DUMP_HASH=b14fff1641466c02').
$tools = 'C:\Dev\kyty_tools'
Remove-Item "$tools\sweep_nologan.txt" -ErrorAction SilentlyContinue
$shirt = Select-String -Path C:\Dev\kyty_play.txt -Pattern '\[skipps\] ps 0xa69bed130df259d6' -Quiet
$last = Select-String -Path C:\Dev\kyty_play.txt -Pattern '(\d+) distinct targets' | Select-Object -Last 1
$count = if ($last) { [int]$last.Matches[0].Groups[1].Value } else { 0 }
$min, $max = (Get-Content "$tools\flip_cfg.txt" -First 1) -split ' ' | ForEach-Object { [int]$_ }
if (-not $shirt -or $count -lt $min -or $count -gt $max) { Set-Content -Path "$tools\sweep_nologan.txt" -Value $count -Encoding ascii; return }
& "$tools\kyty_input.ps1" -WaitMs 100 -Name 'sweep_000_shirt_on' | Out-Null
Set-Content -Path C:\Dev\kyty_skipps.txt -Value 'a69bed130df259d6' -Encoding ascii
Start-Sleep -Milliseconds 1500
foreach ($i in 1..28) { & "$tools\kyty_input.ps1" -WaitMs 100 -Name ("sweep_{0:d3}_noshirt" -f $i) | Out-Null; Start-Sleep 4 }
Remove-Item C:\Dev\kyty_skipps.txt -ErrorAction SilentlyContinue
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_sweep_full.txt" -Force
Set-Content -Path "$tools\sweep_targets.txt" -Value "flip $count" -Encoding ascii
