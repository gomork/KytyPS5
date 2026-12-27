# 12-24: lazy readback (BufferCache::NoteReadbackWanted). One gameplay boot: 30 s as it is, a screenshot, then the file
# C:\Dev\kyty_lazyreadback_off toggled A B B A three times (absent = lazy (the default), present = every range read back), a
# screenshot. Usage: as bench_exe.ps1 -After. Marks: ab_marks_lazydef.txt.
$tools = 'C:\Dev\kyty_tools'
Start-Sleep 30
& "$tools\kyty_input.ps1" -WaitMs 100 -Name lazydef_ab | Out-Null
& "$tools\ab_abba.ps1" -File C:\Dev\kyty_lazyreadback_off -Seconds 12 -Cycles 3 -Out "$tools\ab_marks_lazydef.txt"
Start-Sleep 5
& "$tools\kyty_input.ps1" -WaitMs 100 -Name lazydef_ab_end | Out-Null
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_lazydef_ab_full.txt" -Force
