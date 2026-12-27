# 12-24: which material function shades Logan's arms? Title scene, KYTY_DIAG_SKIP_TARGET=1: a screenshot as it is,
# then one per material function with that function's passes not run (file C:\Dev\kyty_skiptarget.txt).
# Usage: as bench_exe.ps1 -After.
$tools = 'C:\Dev\kyty_tools'
$file  = 'C:\Dev\kyty_skiptarget.txt'
Remove-Item $file, "$tools\sweep_nologan.txt" -ErrorAction SilentlyContinue
# The title scene differs from boot to boot; the ones with Logan have 70 (cabin) or ~150-180 (balcony) material
# functions, the cabin from outside has 34 and another one 14: no sweep there.
$last = Select-String -Path C:\Dev\kyty_play.txt -Pattern '(\d+) distinct targets' | Select-Object -Last 1
$count = if ($last) { [int]$last.Matches[0].Groups[1].Value } else { 0 }
if ($count -lt 60) { Set-Content -Path "$tools\sweep_nologan.txt" -Value $count -Encoding ascii; return }
& "$tools\kyty_input.ps1" -WaitMs 100 -Name 'sweep_000_base' | Out-Null
$targets = @(Select-String -Path C:\Dev\kyty_play.txt -Pattern '^\[skiptarget\] function 0x([0-9a-f]+)' | ForEach-Object { $_.Matches[0].Groups[1].Value } | Select-Object -Unique)
Set-Content -Path "$tools\sweep_targets.txt" -Value ($targets -join "`n") -Encoding ascii
$i = 0
foreach ($t in $targets) {
    $i++
    Set-Content -Path $file -Value $t -Encoding ascii -NoNewline
    Start-Sleep -Milliseconds 2500
    & "$tools\kyty_input.ps1" -WaitMs 100 -Name ("sweep_{0:d3}_{1}" -f $i, $t) | Out-Null
}
Remove-Item $file -ErrorAction SilentlyContinue
Start-Sleep 3
& "$tools\kyty_input.ps1" -WaitMs 100 -Name 'sweep_999_base' | Out-Null
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_sweep_full.txt" -Force
