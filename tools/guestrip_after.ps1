# 12-25: what do the busiest threads execute in gameplay? After 35 s: a screenshot, the threads by CPU time over 4 s,
# then a RIP histogram (sampler\rip.exe, 1500 samples) of the six busiest. Usage: as bench_exe.ps1 -After.
# Output: guestrip_threads.txt, guestrip_<tid>.txt, bench_log_guestrip_full.txt.
$tools = 'C:\Dev\kyty_tools'
Start-Sleep 35
& "$tools\kyty_input.ps1" -WaitMs 100 -Name guestrip | Out-Null
Remove-Item "$tools\guestrip_*.txt" -ErrorAction SilentlyContinue
$p = Get-Process kyty_emulator -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
if ($null -eq $p) { 'no emulator process' | Set-Content "$tools\guestrip_threads.txt"; return }
$before = @{}
foreach ($t in $p.Threads) { try { $before[$t.Id] = $t.TotalProcessorTime.TotalMilliseconds } catch {} }
Start-Sleep 4
$p.Refresh()
$rows = foreach ($t in $p.Threads) {
    try { if ($before.ContainsKey($t.Id)) { [pscustomobject]@{ Id = $t.Id; Ms = [int]($t.TotalProcessorTime.TotalMilliseconds - $before[$t.Id]) } } } catch {}
}
$top = $rows | Sort-Object Ms -Descending | Select-Object -First 6
$top | ForEach-Object { "tid $($_.Id): $($_.Ms) ms of 4000" } | Set-Content "$tools\guestrip_threads.txt"
foreach ($t in $top) {
    & "$tools\sampler\rip.exe" $p.Id $t.Id 1500 "$tools\sampler\guestrip_$($t.Id).bin" > "$tools\guestrip_$($t.Id).txt" 2>&1
}
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_guestrip_full.txt" -Force
