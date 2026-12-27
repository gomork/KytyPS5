# 12-25: per-shader GPU timers ([diag] file C:\Dev\kyty_gpu_timers_on) in gameplay: 16 s as it is (no-wait census:
# passes recorded from memory), then 16 s with C:\Dev\kyty_splitnowait_off (census waited for: only used passes).
# Usage: as bench_exe.ps1 -After. Output: bench_log_timers_full.txt, marks in timers_marks.txt (log bytes).
$tools = 'C:\Dev\kyty_tools'
$log = 'C:\Dev\kyty_play.txt'
Start-Sleep 30
New-Item -ItemType File -Path C:\Dev\kyty_gpu_timers_on -Force | Out-Null
Start-Sleep 4
"nowait $((Get-Item $log).Length)" | Set-Content "$tools\timers_marks.txt" -Encoding ascii
Start-Sleep 14
"end $((Get-Item $log).Length)" | Add-Content "$tools\timers_marks.txt" -Encoding ascii
New-Item -ItemType File -Path C:\Dev\kyty_splitnowait_off -Force | Out-Null
Start-Sleep 5
"waited $((Get-Item $log).Length)" | Add-Content "$tools\timers_marks.txt" -Encoding ascii
Start-Sleep 14
"end $((Get-Item $log).Length)" | Add-Content "$tools\timers_marks.txt" -Encoding ascii
Remove-Item C:\Dev\kyty_splitnowait_off -ErrorAction SilentlyContinue
Remove-Item C:\Dev\kyty_gpu_timers_on -ErrorAction SilentlyContinue
Start-Sleep 4
& "$tools\kyty_input.ps1" -WaitMs 100 -Name timers_end | Out-Null
Copy-Item $log "$tools\bench_log_timers_full.txt" -Force
