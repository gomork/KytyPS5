# 12-25: a run-time switch that changes what the GPU runs side by side: first the title screen with the switch on from
# the start (60 s); only if that is clean, a gameplay boot with the frame-end trace off and on (run_frameend.ps1).
param([string]$Name = 'sp1', [Parameter(Mandatory)][string]$Switch)
$tools = 'C:\Dev\kyty_tools'
$title = & "$tools\run_switch_ab.ps1" -Name "${Name}t" -Switch $Switch -Title
$title
$full = "$tools\bench_log_${Name}t_title_full.txt"
$clean = ($title -match 'fatal: 0') -and (Test-Path $full) -and -not (Select-String -Path $full -Pattern 'ErrorDeviceLost|--- (Fatal )?Error ---' -Quiet)
if (-not $clean) { 'TITLE NOT CLEAN - gameplay boot skipped'; return }
(Select-String -Path $full -Pattern 'split passes side by side 2s' | Select-Object -Last 2).Line
'--- gameplay ---'
& "$tools\run_frameend.ps1" -Name "${Name}g" -Switch $Switch
(Select-String -Path "$tools\bench_log_${Name}g_full.txt" -Pattern 'split passes side by side 2s' | Select-Object -Last 2).Line
