# 12-24: one shader's by-address program on its own: build, then ONE gameplay boot with by-address reads and
# writes on, NO no-wait, breadcrumbs, and KYTY_RTBUF_FORCE=<hash>:<pc>,<pc>.
param([string]$Name = 'force1', [string]$Force = 'fb3ca6c727da6121:80,184,464,308', [int]$Seconds = 60)
$tools = 'C:\Dev\kyty_tools'
$sw    = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on', 'kyty_rtbuf_on', 'kyty_rtbufw_on'
& "$tools\build_main.ps1" *> $null
if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
$env:KYTY_RTBUF_FORCE = $Force
$env:KYTY_BREADCRUMBS = '1'
try {
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds $Seconds -Switches $sw -LimitSeconds 900
    ($out | Select-String -Pattern "^${Name}_game game:|fatal:|TIME LIMIT").Line
} finally {
    $env:KYTY_RTBUF_FORCE = $null; $env:KYTY_BREADCRUMBS = $null
    Remove-Item C:\Dev\kyty_rtbuf_on, C:\Dev\kyty_rtbufw_on -ErrorAction SilentlyContinue
}
$full = "$tools\bench_log_${Name}_game_full.txt"
Copy-Item C:\Dev\kyty_play.txt $full -Force
(Select-String -Path $full -Pattern '^\[rtbuf\] forced|^\[rtbuf\] shader 0xfb3c.*by address in the shader|breadcrumbs: recorded|^\[diag\]   #|ErrorDeviceLost|flag slots' | Select-Object -First 16).Line | ForEach-Object { $_.Substring(0, [Math]::Min(260, $_.Length)) }
python "$tools\perop_log.py" $full 12
& "$tools\gpuclock\gpuclock.exe" get
