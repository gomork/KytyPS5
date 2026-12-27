# 12-24: do the split passes contribute to the picture at all? Screenshot as it is, with EVERY material function's
# passes not run (C:\Dev\kyty_skiptarget.txt = ffffffffffffffff), and back. Usage: as bench_exe.ps1 -After.
$tools = 'C:\Dev\kyty_tools'
$file  = 'C:\Dev\kyty_skiptarget.txt'
Remove-Item $file, "$tools\sweep_nologan.txt" -ErrorAction SilentlyContinue
& "$tools\kyty_input.ps1" -WaitMs 100 -Name 'sweep_000_base' | Out-Null
Set-Content -Path $file -Value 'ffffffffffffffff' -Encoding ascii -NoNewline
Start-Sleep 4
& "$tools\kyty_input.ps1" -WaitMs 100 -Name 'sweep_001_allskipped' | Out-Null
Start-Sleep 3
& "$tools\kyty_input.ps1" -WaitMs 100 -Name 'sweep_002_allskipped' | Out-Null
Remove-Item $file -ErrorAction SilentlyContinue
Start-Sleep 4
& "$tools\kyty_input.ps1" -WaitMs 100 -Name 'sweep_999_base' | Out-Null
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_sweep_full.txt" -Force
Set-Content -Path "$tools\sweep_targets.txt" -Value 'all' -Encoding ascii
