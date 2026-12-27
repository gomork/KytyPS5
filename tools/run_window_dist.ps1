# 12-23: by-address windows: how far from the load that forms its V# does a written by-address buffer lie?
# Build, then ONE gameplay boot with by-address reads and writes on and NO no-wait (stage 1, exact),
# KYTY_DIAG_WINDOW=1, breadcrumbs on.
param([string]$Name = 'window10', [int]$Seconds = 40)
$tools = 'C:\Dev\kyty_tools'
$sw    = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on', 'kyty_rtbuf_on', 'kyty_rtbufw_on'
& "$tools\build_main.ps1" *> $null
if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
$env:KYTY_DIAG_WINDOW = '1'
$env:KYTY_BREADCRUMBS = '1'
try {
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds $Seconds -Switches $sw -LimitSeconds 1200
    ($out | Select-String -Pattern "^${Name}_game game:|fatal:|TIME LIMIT").Line
} finally {
    $env:KYTY_DIAG_WINDOW = $null; $env:KYTY_BREADCRUMBS = $null
    Remove-Item C:\Dev\kyty_rtbuf_on, C:\Dev\kyty_rtbufw_on -ErrorAction SilentlyContinue
}
$full = "$tools\bench_log_${Name}_full.txt"
Copy-Item C:\Dev\kyty_play.txt $full -Force
(Select-String -Path $full -Pattern 'breadcrumbs: recorded|^\[diag\]   #|^Error|invalid buffer|BufferCache:').Line | Select-Object -First 8
$lines = (Select-String -Path $full -Pattern 'window distance 2s').Line
"distance lines: " + @($lines).Count
$lines | Select-Object -Last 12
& "$tools\gpuclock\gpuclock.exe" get
