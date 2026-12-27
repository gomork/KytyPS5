# Chain dispatches side by side on the DEFAULT programs (no by-address switches), on/off inside one gameplay boot
# (file C:\Dev\kyty_chainpar_on): 20 s, then 45 s with the switch (the programs that read their flat DWORDs by address
# are asked for and built), a screenshot, then A B B A three times (12 s each; absent = fences as before), a
# screenshot with the switch off. Usage: as bench_exe.ps1 -After. Marks: ab_marks_chainpar.txt.
$tools = 'C:\Dev\kyty_tools'
Start-Sleep 20
New-Item -ItemType File -Path C:\Dev\kyty_chainpar_on -Force | Out-Null
Start-Sleep 45
& "$tools\kyty_input.ps1" -WaitMs 100 -Name chainpar_plain_on | Out-Null
& "$tools\ab_abba.ps1" -File C:\Dev\kyty_chainpar_on -Seconds 12 -Cycles 3 -Out "$tools\ab_marks_chainpar.txt"
Start-Sleep 5
& "$tools\kyty_input.ps1" -WaitMs 100 -Name chainpar_plain_off | Out-Null
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_chainpar_ab_full.txt" -Force
