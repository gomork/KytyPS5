# 12-24: lazy readback: build, title with the switch on; gameplay A B B A only if the title run had no fatal line.
param([string]$Name = 'lazyd1')
$tools = 'C:\Dev\kyty_tools'
& "$tools\run_lazydef.ps1" -Name "${Name}t" -Build -Title
if ($LASTEXITCODE -ne 0) { 'BUILD FAILED'; exit 1 }
$full = "$tools\bench_log_${Name}t_title_full.txt"
if (-not (Test-Path $full)) { 'NO TITLE LOG'; exit 1 }
$bad = @(Select-String -Path $full -Pattern 'Fatal Error|Error ---|DeviceLost').Count
if ($bad -ne 0) { "TITLE RUN HAD $bad FATAL LINES - no gameplay boot"; exit 1 }
"== title clean, gameplay A B B A"
& "$tools\run_lazydef.ps1" -Name "${Name}g"
