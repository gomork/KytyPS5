# 12-25: check of a switch that became the default (its OFF file is given): title 60 s on the default, then early
# gameplay screenshots (default / off / off / default), then the same-boot A/B (A = default, B = off file present).
#   run_newdefault.ps1 -Name spd -OffSwitch C:\Dev\kyty_splitpar_off -Diag 'split passes side by side 2s'
param([string]$Name = 'spd', [Parameter(Mandatory)][string]$OffSwitch, [string]$Diag = '')
$tools = 'C:\Dev\kyty_tools'
$title = & "$tools\run_switch_ab.ps1" -Name "${Name}t" -Switch C:\Dev\kyty_dummy_on -Title
$title
$full = "$tools\bench_log_${Name}t_title_full.txt"
$clean = ($title -match 'fatal: 0') -and (Test-Path $full) -and -not (Select-String -Path $full -Pattern 'ErrorDeviceLost|--- (Fatal )?Error ---' -Quiet)
if (-not $clean) { 'TITLE NOT CLEAN - gameplay boots skipped'; return }
if ($Diag) { (Select-String -Path $full -Pattern $Diag | Select-Object -Last 2).Line }
'--- gameplay shots (off1/off2 = default, on1/on2 = off file present) ---'
& "$tools\run_shots.ps1" -Name "${Name}s" -Switch $OffSwitch
'--- gameplay A/B (A = default, B = off file present) ---'
& "$tools\run_switch_ab.ps1" -Name "${Name}g" -Switch $OffSwitch -Lines 'split passes side by side 2s'
