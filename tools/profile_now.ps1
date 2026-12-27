# Profile the running emulator: busiest threads by CPU over 5 s, then sample them for 20 s.
$p = Get-Process kyty_emulator | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
$exeDir = Split-Path $p.Path
"title: " + $p.MainWindowTitle
$t0 = @{}; foreach ($t in $p.Threads) { try { $t0[$t.Id] = $t.TotalProcessorTime.TotalMilliseconds } catch {} }
Start-Sleep 5
$p.Refresh()
$busy = foreach ($t in $p.Threads) {
    try { [pscustomobject]@{ Id = $t.Id; Ms = $t.TotalProcessorTime.TotalMilliseconds - $t0[$t.Id] } } catch {}
}
$top = $busy | Sort-Object Ms -Descending | Select-Object -First 6
"busiest threads over 5 s (CPU ms):"
$top | ForEach-Object { "  tid {0}: {1:N0} ms ({2:N0}%)" -f $_.Id, $_.Ms, ($_.Ms / 50) }
# 12-26: six threads (both execution lanes), and the build directory in the symbol path: the PDB lies there, not
# next to the installed exe - without it functions without an exported name show under their neighbour's.
$tids = ($top | Select-Object -First 6).Id
& 'C:\Dev\kyty_tools\sampler\sampler.exe' $p.Id 20 "$exeDir;C:\Dev\KytyPS5\_Build\windows" @tids
