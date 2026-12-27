# Samples the running emulator: fps (window title) every 4 s for 6 samples, CPU share over that
# time, and the last diag lines of interest from the play log.
param([string]$Label)
$log = 'C:\Dev\kyty_play.txt'
$p = Get-Process kyty_emulator | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
$cores = [Environment]::ProcessorCount
$start = (Get-Content $log | Measure-Object -Line).Lines
$cpu0 = $p.TotalProcessorTime.TotalMilliseconds; $t0 = Get-Date
$fps = @()
foreach ($i in 1..6) { Start-Sleep 4; $fps += [int][regex]::Match((Get-Process -Id $p.Id).MainWindowTitle, 'fps: (\d+)').Groups[1].Value }
$cpu = ((Get-Process -Id $p.Id).TotalProcessorTime.TotalMilliseconds - $cpu0) / ((Get-Date) - $t0).TotalMilliseconds / $cores * 100
$new = Get-Content $log | Select-Object -Skip $start
$diag = (@('write track 2s', 'sync downloads 2s:', 'gpu compute time', 'lazy protection 2s', 'page protection 2s', 'fault latency 2s', 'flush causes 2s') | ForEach-Object {
    ($new | Select-String $_ | Select-Object -Last 1).Line }) -join ' || '
"{0}: fps {1:N1} ({2}) | CPU {3:N0}% | {4}" -f $Label, (($fps | Measure-Object -Average).Average), ($fps -join ','), $cpu, ($diag -replace '\[diag\] ', '')
