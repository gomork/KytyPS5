# 12-24: dump of pixel shaders named in KYTY_DIAG_DUMP_HASH at the title (a scene with Logan): a screenshot,
# 20 s for the dumps to be written. Usage: as bench_exe.ps1 -After.
$tools = 'C:\Dev\kyty_tools'
Remove-Item "$tools\sweep_nologan.txt" -ErrorAction SilentlyContinue
$last = Select-String -Path C:\Dev\kyty_play.txt -Pattern '(\d+) distinct targets' | Select-Object -Last 1
$count = if ($last) { [int]$last.Matches[0].Groups[1].Value } else { 0 }
if ($count -lt 60) { Set-Content -Path "$tools\sweep_nologan.txt" -Value $count -Encoding ascii; return }
& "$tools\kyty_input.ps1" -WaitMs 100 -Name 'sweep_000_base' | Out-Null
Start-Sleep 15
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_sweep_full.txt" -Force
Set-Content -Path "$tools\sweep_targets.txt" -Value 'dump' -Encoding ascii
