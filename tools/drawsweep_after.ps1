# 12-25: which draw of ONE pixel shader paints what: a title scene with Logan's shirt shader; the shirt is dropped,
# then each distinct index count of the shader in drawsweep_cfg.txt (listed by "[psdraw]", needs
# KYTY_DIAG_DUMP_HASH=<hash>) is dropped in turn (C:/Dev/kyty_skipdraw.txt), a screenshot each.
# Usage: as bench_exe.ps1 -After.
$tools = 'C:\Dev\kyty_tools'
Remove-Item "$tools\sweep_nologan.txt" -ErrorAction SilentlyContinue
$shirt = Select-String -Path C:\Dev\kyty_play.txt -Pattern '\[skipps\] ps 0xa69bed130df259d6' -Quiet
$last = Select-String -Path C:\Dev\kyty_play.txt -Pattern '(\d+) distinct targets' | Select-Object -Last 1
$count = if ($last) { [int]$last.Matches[0].Groups[1].Value } else { 0 }
if (-not $shirt -or $count -lt 60) { Set-Content -Path "$tools\sweep_nologan.txt" -Value $count -Encoding ascii; return }
$hash = (Get-Content "$tools\drawsweep_cfg.txt" -First 1).Trim()
& "$tools\kyty_input.ps1" -WaitMs 100 -Name 'sweep_0000_shirt_on' | Out-Null
Set-Content -Path C:\Dev\kyty_skipps.txt -Value 'a69bed130df259d6' -Encoding ascii
Start-Sleep 3
& "$tools\kyty_input.ps1" -WaitMs 100 -Name 'sweep_0001_base' | Out-Null
$parts = Select-String -Path C:\Dev\kyty_play.txt -Pattern "\[psdraw\] ps 0x$hash index count (\d+)" | ForEach-Object { $_.Matches[0].Groups[1].Value } | Select-Object -Unique
$n = 2
foreach ($part in $parts) {
    Set-Content -Path C:\Dev\kyty_skipdraw.txt -Value "$hash $part" -Encoding ascii
    Start-Sleep -Milliseconds 1500
    & "$tools\kyty_input.ps1" -WaitMs 100 -Name ("sweep_{0:d4}_ic{1}" -f $n, $part) | Out-Null
    $n++
}
Remove-Item C:\Dev\kyty_skipdraw.txt, C:\Dev\kyty_skipps.txt -ErrorAction SilentlyContinue
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_sweep_full.txt" -Force
Set-Content -Path "$tools\sweep_targets.txt" -Value $parts -Encoding ascii
