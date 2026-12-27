# Samples the running emulator's GPU thread for $Seconds, counting only samples with $Only on the stack.
param([string]$Only = 'ProcessGraphicsQueue', [int]$Seconds = 30, [string]$Out = 'C:\Dev\kyty_tools\profile_queue.txt', [string]$Focus = '')
$p = Get-Process kyty_emulator | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
$exeDir = Split-Path $p.Path
$t0 = @{}; foreach ($t in $p.Threads) { try { $t0[$t.Id] = $t.TotalProcessorTime.TotalMilliseconds } catch {} }
Start-Sleep 4
$p.Refresh()
$busy = foreach ($t in $p.Threads) { try { [pscustomobject]@{ Id = $t.Id; Ms = $t.TotalProcessorTime.TotalMilliseconds - $t0[$t.Id] } } catch {} }
$tids = ($busy | Sort-Object Ms -Descending | Select-Object -First 3).Id
$env:SAMPLER_ONLY = $Only
if ($Focus) { $env:SAMPLER_FOCUS = $Focus }
& 'C:\Dev\kyty_tools\sampler\sampler_only.exe' $p.Id $Seconds $exeDir @tids 2>&1 | Out-File -Encoding utf8 $Out
$env:SAMPLER_ONLY = $null; $env:SAMPLER_FOCUS = $null
