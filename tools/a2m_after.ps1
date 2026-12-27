# 12-24: alpha-to-mask experiment at the title: screenshots with the emulation as it is, with the file
# C:\Dev\kyty_a2m_off (no alpha-to-coverage), and back. Usage: as bench_exe.ps1 -After.
$tools = 'C:\Dev\kyty_tools'
& "$tools\kyty_input.ps1" -WaitMs 100 -Name a2m_1_on | Out-Null
New-Item -ItemType File -Path C:\Dev\kyty_a2m_off -Force | Out-Null
Start-Sleep 12
& "$tools\kyty_input.ps1" -WaitMs 100 -Name a2m_2_off | Out-Null
Remove-Item C:\Dev\kyty_a2m_off -ErrorAction SilentlyContinue
Start-Sleep 12
& "$tools\kyty_input.ps1" -WaitMs 100 -Name a2m_3_on | Out-Null
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_a2m_full.txt" -Force
