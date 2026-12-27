# 12-25: where the execution thread(s) spend their time by guest queue and by shared part of the renderer
# (sampler\domains.exe), 25 s early in gameplay. Usage: as bench_exe.ps1 -After. Output: domains_now.txt, the log.
$tools = 'C:\Dev\kyty_tools'
Start-Sleep 8
$p = Get-Process kyty_emulator | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
if (-not $p) { 'no emulator process' | Out-File "$tools\domains_now.txt"; return }
$exeDir = Split-Path $p.Path
$t0 = @{}; foreach ($t in $p.Threads) { try { $t0[$t.Id] = $t.TotalProcessorTime.TotalMilliseconds } catch {} }
Start-Sleep 4
$p.Refresh()
$busy = foreach ($t in $p.Threads) { try { [pscustomobject]@{ Id = $t.Id; Ms = $t.TotalProcessorTime.TotalMilliseconds - $t0[$t.Id] } } catch {} }
$tids = ($busy | Sort-Object Ms -Descending | Select-Object -First 8).Id
$out = @("title: " + $p.MainWindowTitle)
$out += & "$tools\sampler\domains.exe" $p.Id 25 $exeDir @tids
$out | Out-File -Encoding utf8 "$tools\domains_now.txt"
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_domains_full.txt" -Force
