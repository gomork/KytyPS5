# GPU timers on; direct thread-count dispatch on 24 s, off 24 s (file kyty_threaddims_cpu_off), on 12 s.
$t = 'C:\Dev\kyty_gpu_timers_on'; $f = 'C:\Dev\kyty_threaddims_cpu_off'; $log = 'C:\Dev\kyty_play.txt'
$out = 'C:\Dev\kyty_tools\ab_marks_tdims.txt'
Remove-Item $f -ErrorAction SilentlyContinue
New-Item -ItemType File -Path $t -Force | Out-Null
Start-Sleep 6
Set-Content -Path $out -Value "absent $((Get-Item $log).Length)" -Encoding ascii
Start-Sleep 24
Add-Content -Path $out -Value "end $((Get-Item $log).Length)" -Encoding ascii
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "tdims_on" | Out-Null
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 5
Add-Content -Path $out -Value "present $((Get-Item $log).Length)" -Encoding ascii
Start-Sleep 24
Add-Content -Path $out -Value "end $((Get-Item $log).Length)" -Encoding ascii
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "tdims_off" | Out-Null
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 5
Add-Content -Path $out -Value "absent $((Get-Item $log).Length)" -Encoding ascii
Start-Sleep 12
Add-Content -Path $out -Value "end $((Get-Item $log).Length)" -Encoding ascii
Remove-Item $t -ErrorAction SilentlyContinue
Copy-Item $log C:\Dev\kyty_tools\bench_log_tdims_ab.txt -Force
