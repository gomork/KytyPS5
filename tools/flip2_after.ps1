# 12-25: does dropping the draws of ONE pixel shader for a few seconds turn the uncovered skin dark for good?
# A title scene with Logan's shirt shader: drop the shirt (5 screenshots over 20 s), then also drop the shader
# named in flip2_cfg.txt for 3 s (1 screenshot), then the shirt alone again (10 screenshots over 40 s).
# Usage: as bench_exe.ps1 -After.
$tools = 'C:\Dev\kyty_tools'
Remove-Item "$tools\sweep_nologan.txt" -ErrorAction SilentlyContinue
$shirt = Select-String -Path C:\Dev\kyty_play.txt -Pattern '\[skipps\] ps 0xa69bed130df259d6' -Quiet
$last = Select-String -Path C:\Dev\kyty_play.txt -Pattern '(\d+) distinct targets' | Select-Object -Last 1
$count = if ($last) { [int]$last.Matches[0].Groups[1].Value } else { 0 }
if (-not $shirt -or $count -lt 60) { Set-Content -Path "$tools\sweep_nologan.txt" -Value $count -Encoding ascii; return }
$other = (Get-Content "$tools\flip2_cfg.txt" -First 1).Trim()
& "$tools\kyty_input.ps1" -WaitMs 100 -Name 'sweep_000_shirt_on' | Out-Null
Set-Content -Path C:\Dev\kyty_skipps.txt -Value 'a69bed130df259d6' -Encoding ascii
Start-Sleep -Milliseconds 1500
foreach ($i in 1..5) { & "$tools\kyty_input.ps1" -WaitMs 100 -Name ("sweep_{0:d3}_before" -f $i) | Out-Null; Start-Sleep 4 }
Set-Content -Path C:\Dev\kyty_skipps.txt -Value "a69bed130df259d6 $other" -Encoding ascii
Start-Sleep 3
& "$tools\kyty_input.ps1" -WaitMs 100 -Name 'sweep_006_during' | Out-Null
Set-Content -Path C:\Dev\kyty_skipps.txt -Value 'a69bed130df259d6' -Encoding ascii
Start-Sleep -Milliseconds 1500
foreach ($i in 7..16) { & "$tools\kyty_input.ps1" -WaitMs 100 -Name ("sweep_{0:d3}_after" -f $i) | Out-Null; Start-Sleep 4 }
Remove-Item C:\Dev\kyty_skipps.txt -ErrorAction SilentlyContinue
Start-Sleep 3
& "$tools\kyty_input.ps1" -WaitMs 100 -Name 'sweep_017_shirt_on' | Out-Null
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_sweep_full.txt" -Force
Set-Content -Path "$tools\sweep_targets.txt" -Value "flip2 $count" -Encoding ascii
