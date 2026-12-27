# 12-25: run_switch_ab.ps1 at the title (switch on from the start), then - only if that was clean - in gameplay (A/B).
param([string]$Name = 'sw1', [Parameter(Mandatory)][string]$Switch, [string[]]$Env = @(), [string[]]$Lines = @('walker window batch 2s'))
$tools = 'C:\Dev\kyty_tools'
$title = & "$tools\run_switch_ab.ps1" -Name "${Name}t" -Switch $Switch -Title -Env $Env
$title
$full = "$tools\bench_log_${Name}t_title_full.txt"
$clean = ($title -match 'fatal: 0') -and (Test-Path $full) -and -not (Select-String -Path $full -Pattern 'ErrorDeviceLost|--- (Fatal )?Error ---' -Quiet)
if (-not $clean) { 'TITLE NOT CLEAN - gameplay boot skipped'; return }
'--- gameplay ---'
& "$tools\run_switch_ab.ps1" -Name "${Name}g" -Switch $Switch -Env $Env -Lines $Lines
