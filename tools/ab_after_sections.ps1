# Same-session A/B of the resolve thread's resource sections (file C:\Dev\kyty_resolve_sections_off present = off):
# screenshots on / off / on, then timed rounds. Usage: as bench_exe.ps1 -After.
$f = 'C:\Dev\kyty_resolve_sections_off'
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 3
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "sections_on1" | Out-Null
New-Item -ItemType File -Path $f -Force | Out-Null
Start-Sleep 6
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "sections_off" | Out-Null
Remove-Item $f -ErrorAction SilentlyContinue
Start-Sleep 6
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "sections_on2" | Out-Null
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $f -Rounds 3 -Seconds 14 -Out C:\Dev\kyty_tools\ab_marks_sections.txt
Remove-Item $f -ErrorAction SilentlyContinue
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_sections_ab.txt -Force
