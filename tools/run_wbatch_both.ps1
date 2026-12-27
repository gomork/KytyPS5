# 12-25: walker window batch: title with the switch on; gameplay A B B A only if the title run had no fatal line.
# (Build first with build_main.ps1 and check it.)
param([string]$Name = 'wb1')
$tools = 'C:\Dev\kyty_tools'
& "$tools\run_wbatch.ps1" -Name "${Name}t" -Title
$full = "$tools\bench_log_${Name}t_title_full.txt"
if (-not (Test-Path $full)) { 'NO TITLE LOG'; exit 1 }
$bad = @(Select-String -Path $full -Pattern 'Fatal Error|Error ---|DeviceLost').Count
if ($bad -ne 0) { "TITLE RUN HAD $bad FATAL LINES - no gameplay boot"; exit 1 }
"== title clean, gameplay A B B A"
& "$tools\run_wbatch.ps1" -Name "${Name}g"
