# Round 2 of 12-23: main build (sync trace diag), an LTO build without AVX2, a trace boot, then base / lto2 / ltob.
$tools = 'C:\Dev\kyty_tools'
& "$tools\build_main.ps1" *> $null
$code = $LASTEXITCODE
"main build exit $code"
if ($code -ne 0) { Get-Content "$tools\build_main.log" -Tail 30; exit 1 }
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\trace1.exe" -Force
"== ThinLTO build without AVX2"
& "$tools\build_variant.ps1" -Name ltob -Lto thin
Copy-Item C:\Dev\KytyPS5\_Build\windows_ltob\kyty_emulator.exe "$tools\exe\ltob.exe" -Force
"== trace boot"
$out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\trace1.exe" -Tag trace1 -Game -Seconds 20 -After "$tools\ab_after_synctrace.ps1" -Switches kyty_recordthread_on,kyty_pipeline_on,kyty_resolve_on -LimitSeconds 1500
($out | Select-String -Pattern '^trace1 game:|fatal:|TIME LIMIT').Line
Remove-Item C:\Dev\kyty_trace_sync_on -ErrorAction SilentlyContinue
if (Test-Path C:\Dev\kyty_trace_sync.txt) {
    Copy-Item C:\Dev\kyty_trace_sync.txt "$tools\trace_sync_1.txt" -Force
    python "$tools\sync_sim.py" "$tools\trace_sync_1.txt"
}
"== benchmark round 2"
& "$tools\pgo_bench.ps1" -Names pipe_s2c, lto2, ltob -Suffix '_r2'
