# 12-24: the comparison again on the build with the command-order fix (load stall): three states in one boot,
# the default-programs A B B A, and two boots with chainpar on from the start. Builds first.
param([string]$Name = 'fixc')
$tools = 'C:\Dev\kyty_tools'
& "$tools\build_main.ps1" *> $null
if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
"== $(Get-Date -Format HH:mm) three states (plain / full stack / default + chainpar)"
& "$tools\run_ab3.ps1" -Name "${Name}3"
"== $(Get-Date -Format HH:mm) default programs, chainpar A B B A"
& "$tools\run_chainpar_ab.ps1" -Name "${Name}p" -Plain
"== $(Get-Date -Format HH:mm) chainpar from the start #1"
& "$tools\run_chainpar_boot.ps1" -Name "${Name}b1"
"== $(Get-Date -Format HH:mm) chainpar from the start #2"
& "$tools\run_chainpar_boot.ps1" -Name "${Name}b2"
"== $(Get-Date -Format HH:mm) done"
Get-ChildItem C:\Dev -Filter 'kyty_*_on' | ForEach-Object { "LEFTOVER $($_.Name)" }
Get-ChildItem $tools -Filter "stall_${Name}*" | ForEach-Object { "STALL FILE $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
