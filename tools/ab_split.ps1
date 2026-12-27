# Thread split by guest queue (start-up switch): two gameplay boots of the same binary, split on and off.
# ab_split.ps1 -Exe C:\Dev\kyty_tools\exe\x.exe -Tag x [-Seconds n]
param([string]$Exe, [string]$Tag, [int]$Seconds = 60)
$switch = 'C:\Dev\kyty_threadsplit_on'
New-Item $switch -ItemType File -Force | Out-Null
try { & C:\Dev\kyty_tools\bench_exe.ps1 -Exe $Exe -Tag "${Tag}_on" -Game -Seconds $Seconds }
finally { Remove-Item $switch -ErrorAction SilentlyContinue }
& C:\Dev\kyty_tools\bench_exe.ps1 -Exe $Exe -Tag "${Tag}_off" -Game -Seconds $Seconds
& C:\Dev\kyty_tools\gpuclock\gpuclock.exe get
