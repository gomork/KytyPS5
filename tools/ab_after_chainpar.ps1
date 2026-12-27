# Chain dispatches side by side, on/off inside one gameplay boot (file C:\Dev\kyty_chainpar_on), with the no-wait
# switch present throughout: 60 s for the by-address programs and the bounds, 45 s with the switch for the programs
# that read their flat DWORDs by address to be built, then A B B A three times (12 s each; absent = fences as
# before, present = runs side by side). Usage: as bench_exe.ps1 -After. Marks: ab_marks_chainpar.txt.
$tools = 'C:\Dev\kyty_tools'
New-Item -ItemType File -Path C:\Dev\kyty_window_nowait_on -Force | Out-Null
Start-Sleep 60
New-Item -ItemType File -Path C:\Dev\kyty_chainpar_on -Force | Out-Null
Start-Sleep 45
& "$tools\kyty_input.ps1" -WaitMs 100 -Name chainpar_on | Out-Null
& "$tools\ab_abba.ps1" -File C:\Dev\kyty_chainpar_on -Seconds 12 -Cycles 3 -Out "$tools\ab_marks_chainpar.txt"
Start-Sleep 5
& "$tools\kyty_input.ps1" -WaitMs 100 -Name chainpar_off | Out-Null
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_chainpar_ab_full.txt" -Force
