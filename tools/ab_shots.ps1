# Screenshots in one session with the kept-links switch on, off and on again (picture comparison),
# then the timed A/B of the switch.
param([string]$File = 'C:\Dev\kyty_linkversions_off', [string]$Tag = 'links')
Remove-Item $File -ErrorAction SilentlyContinue
Start-Sleep 5
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "${Tag}_on1" | Out-Null
New-Item -ItemType File -Path $File -Force | Out-Null
Start-Sleep 8
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "${Tag}_off" | Out-Null
Remove-Item $File -ErrorAction SilentlyContinue
Start-Sleep 8
& C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "${Tag}_on2" | Out-Null
& C:\Dev\kyty_tools\ab_toggle.ps1 -File $File -Rounds 2 -Seconds 30 -Out C:\Dev\kyty_tools\ab_marks_links.txt
