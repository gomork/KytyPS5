# 12-24: chain dispatches side by side (file C:\Dev\kyty_chainpar_on). Build (unless -NoBuild), then ONE boot with
# everything on: -Title = title screen only with the switch present from the start (first check of a change to what
# the GPU executes), else gameplay with the switch set after the bounds are learned and a dispatch trace
# (chainpar_after.ps1). -Env 'KYTY_CHAINPAR=3',...
param([string]$Name = 'cpar1', [string[]]$Env = @(), [switch]$Title, [switch]$NoBuild)
$tools = 'C:\Dev\kyty_tools'
$sw    = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on', 'kyty_rtbuf_on', 'kyty_rtbufw_on', 'kyty_window_nowait_on'
if ($Title) { $sw += 'kyty_chainpar_on' }
if (-not $NoBuild) {
    & "$tools\build_main.ps1" *> $null
    if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
}
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
$names = @()
foreach ($pair in $Env) { $n, $v = $pair -split '=', 2; Set-Item "env:$n" $v; $names += $n }
$env:KYTY_BREADCRUMBS = '1'
Remove-Item "$tools\bench_log_chainpar_full.txt", C:\Dev\kyty_dispatch_seq0.txt, C:\Dev\kyty_dispatch_seq1.txt -ErrorAction SilentlyContinue
$tag = if ($Title) { "${Name}_title" } else { "${Name}_game" }
try {
    if ($Title) {
        $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag $tag -Seconds 70 -Switches $sw -LimitSeconds 600
    } else {
        $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag $tag -Game -Seconds 30 -Switches $sw -After "$tools\chainpar_after.ps1" -LimitSeconds 900
    }
    ($out | Select-String -Pattern "^$tag |fatal:|TIME LIMIT").Line
} finally {
    $env:KYTY_BREADCRUMBS = $null
    foreach ($n in $names) { Remove-Item "env:$n" -ErrorAction SilentlyContinue }
    Remove-Item C:\Dev\kyty_rtbuf_on, C:\Dev\kyty_rtbufw_on, C:\Dev\kyty_window_nowait_on, C:\Dev\kyty_dispatch_seq_on, C:\Dev\kyty_chainpar_on -ErrorAction SilentlyContinue
}
$full = "$tools\bench_log_${tag}_full.txt"
if ($Title) { Copy-Item C:\Dev\kyty_play.txt $full -Force }
elseif (Test-Path "$tools\bench_log_chainpar_full.txt") { Copy-Item "$tools\bench_log_chainpar_full.txt" $full -Force }
if (Test-Path C:\Dev\kyty_dispatch_seq0.txt) {
    Copy-Item C:\Dev\kyty_dispatch_seq0.txt "$tools\seq_${Name}_0.txt" -Force
    "trace: $tools\seq_${Name}_0.txt"
}
if (Test-Path $full) {
    (Select-String -Path $full -Pattern 'ErrorDeviceLost|breadcrumbs: recorded|^\[chainpar\]|flag slots|fills NO flat' | Select-Object -First 14).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(300, $_.Length)) }
    (Select-String -Path $full -Pattern 'compute batches 2s|thread-count dispatches 2s' | Select-Object -Last 4).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(420, $_.Length)) }
    python "$tools\perop_log.py" $full 12
}
& "$tools\gpuclock\gpuclock.exe" get
