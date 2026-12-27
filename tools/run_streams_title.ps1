# 12-25: two-stream build, title checks: (1) the default path, (2) two execution lanes with two command streams
# (KYTY_EXEC2=1, KYTY_EXEC2_STREAMS=<Streams>), strict order. The second only if the first is clean.
param([string]$Name = 'st1', [string]$Streams = '2', [switch]$SkipDefault, [string[]]$Also = @())
$tools = 'C:\Dev\kyty_tools'
$lines = 'exec lane 0 2s', 'exec lane 1 2s', 'reserved ticks 2s', 'recorders 2s', 'recorder overlap 2s', '^\[exec2\]'
function Clean($out, $full) { (($out | Out-String) -match 'fatal: 0') -and (Test-Path $full) -and -not (Select-String -Path $full -Pattern 'ErrorDeviceLost|--- (Fatal )?Error ---' -Quiet) }
if (-not $SkipDefault) {
    '=== default path, title'
    $out = & "$tools\run_switch_ab.ps1" -Name "${Name}d" -Switch C:\Dev\kyty_dummy_on -Title
    $out | Where-Object { $_ -notmatch '^fps |gaps ' }
    if (-not (Clean $out "$tools\bench_log_${Name}d_title_full.txt")) { 'DEFAULT TITLE NOT CLEAN - stopped'; return }
}
"=== two lanes, two streams ($Streams), title"
$out = & "$tools\run_switch_ab.ps1" -Name "${Name}s" -Switch C:\Dev\kyty_dummy_on -Title -Env KYTY_EXEC2=1, "KYTY_EXEC2_STREAMS=$Streams" -Also $Also
$out | Where-Object { $_ -notmatch '^fps |gaps ' }
$full = "$tools\bench_log_${Name}s_title_full.txt"
if (Test-Path $full) { foreach ($l in $lines) { (Select-String -Path $full -Pattern $l | Select-Object -Last 1).Line | ForEach-Object { if ($_) { $_.Substring(0, [Math]::Min(420, $_.Length)) } } } }
if (-not (Clean $out $full)) { 'STREAMS TITLE NOT CLEAN' }
