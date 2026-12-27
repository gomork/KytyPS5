# One gameplay boot with the thread split on (start-up switch): split_on_once.ps1 -Exe path -Tag x [-Seconds n]
param([string]$Exe, [string]$Tag, [int]$Seconds = 60)
$switch = 'C:\Dev\kyty_threadsplit_on'
New-Item $switch -ItemType File -Force | Out-Null
try { & C:\Dev\kyty_tools\bench_exe.ps1 -Exe $Exe -Tag $Tag -Game -Seconds $Seconds }
finally { Remove-Item $switch -ErrorAction SilentlyContinue }
& C:\Dev\kyty_tools\gpuclock\gpuclock.exe get
