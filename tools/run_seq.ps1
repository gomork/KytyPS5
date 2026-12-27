# 12-24: build, then ONE gameplay boot with everything on (by-address + no-wait) and two dispatch sequence traces
# (seq_after.ps1): trace 0 in the no-wait state, trace 1 with the chain waiting.
param([string]$Name = 'seq1', [string[]]$Env = @())
$tools = 'C:\Dev\kyty_tools'
$sw    = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on', 'kyty_rtbuf_on', 'kyty_rtbufw_on', 'kyty_window_nowait_on'
& "$tools\build_main.ps1" *> $null
if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
$names = @()
foreach ($pair in $Env) { $n, $v = $pair -split '=', 2; Set-Item "env:$n" $v; $names += $n }
$env:KYTY_BREADCRUMBS = '1'
try {
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 30 -Switches $sw -After "$tools\seq_after.ps1" -LimitSeconds 900
    ($out | Select-String -Pattern "^${Name}_game game:|fatal:|TIME LIMIT").Line
} finally {
    $env:KYTY_BREADCRUMBS = $null
    foreach ($n in $names) { Remove-Item "env:$n" -ErrorAction SilentlyContinue }
    Remove-Item C:\Dev\kyty_rtbuf_on, C:\Dev\kyty_rtbufw_on, C:\Dev\kyty_window_nowait_on, C:\Dev\kyty_dispatch_seq_on -ErrorAction SilentlyContinue
}
foreach ($i in 0, 1) {
    if (Test-Path "C:\Dev\kyty_dispatch_seq$i.txt") {
        Copy-Item "C:\Dev\kyty_dispatch_seq$i.txt" "$tools\seq_${Name}_$i.txt" -Force
        "trace ${i}: $tools\seq_${Name}_$i.txt, $((Get-Content "$tools\seq_${Name}_$i.txt" | Measure-Object -Line).Lines) lines"
    } else { "NO TRACE $i written" }
}
$full = "$tools\bench_log_seq_full.txt"
if (Test-Path $full) {
    Copy-Item $full "$tools\bench_log_${Name}_full.txt" -Force
    (Select-String -Path $full -Pattern 'ErrorDeviceLost' | Select-Object -First 4).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(300, $_.Length)) }
    (Select-String -Path $full -Pattern 'compute batches 2s|thread-count dispatches 2s' | Select-Object -Last 2).Line | ForEach-Object { $_.Substring(0, [Math]::Min(330, $_.Length)) }
}
& "$tools\gpuclock\gpuclock.exe" get
