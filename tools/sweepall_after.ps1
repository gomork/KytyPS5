# 12-24: which draws / compute dispatches make Logan's arms dark? Title scene chosen by its number of material
# functions (sweep_cfg.txt: "<min> <max>", default 60 100 = the cabin, where he sits still). KYTY_DIAG_SKIP_PS=1:
# a screenshot as it is, then one per pixel shader (C:\Dev\kyty_skipps.txt) and one per plain compute program
# (C:\Dev\kyty_skipcs.txt) with its draws / dispatches dropped. Usage: as bench_exe.ps1 -After.
$tools = 'C:\Dev\kyty_tools'
$ps    = 'C:\Dev\kyty_skipps.txt'
$cs    = 'C:\Dev\kyty_skipcs.txt'
Remove-Item $ps, $cs, "$tools\sweep_nologan.txt" -ErrorAction SilentlyContinue
$min, $max = 60, 100
$keep = ''; $kinds = @('ps', 'cs')
if (Test-Path "$tools\sweep_cfg.txt") {
    $cfg = (Get-Content "$tools\sweep_cfg.txt" -First 1) -split ' '
    $min = [int]$cfg[0]; $max = [int]$cfg[1]
    if ($cfg.Count -gt 2 -and $cfg[2] -ne '-') { $keep = $cfg[2] + ' ' }   # a pixel shader that stays dropped
    if ($cfg.Count -gt 3 -and $cfg[3] -eq 'ps') { $kinds = @('ps') }
}
$last  = Select-String -Path C:\Dev\kyty_play.txt -Pattern '(\d+) distinct targets' | Select-Object -Last 1
$count = if ($last) { [int]$last.Matches[0].Groups[1].Value } else { 0 }
if ($count -lt $min -or $count -gt $max) { Set-Content -Path "$tools\sweep_nologan.txt" -Value $count -Encoding ascii; return }
Start-Sleep 20   # every shader of the scene has been met
if ($keep) { Set-Content -Path $ps -Value $keep -Encoding ascii -NoNewline; Start-Sleep 2 }
& "$tools\kyty_input.ps1" -WaitMs 100 -Name 'sweep_0000_base' | Out-Null
$i = 0
foreach ($kind in $kinds) {
    $file = if ($kind -eq 'ps') { $ps } else { $cs }
    $list = @(Select-String -Path C:\Dev\kyty_play.txt -Pattern "^\[skip$kind\] $kind 0x([0-9a-f]+)" | ForEach-Object { $_.Matches[0].Groups[1].Value } | Select-Object -Unique)
    foreach ($t in $list) {
        $i++
        Set-Content -Path $file -Value $(if ($kind -eq 'ps') { $keep + $t } else { $t }) -Encoding ascii -NoNewline
        Start-Sleep -Milliseconds 1500
        & "$tools\kyty_input.ps1" -WaitMs 100 -Name ("sweep_{0:d4}_{1}{2}" -f $i, $kind, $t) | Out-Null
    }
    if ($kind -eq 'ps' -and $keep) { Set-Content -Path $file -Value $keep -Encoding ascii -NoNewline } else { Remove-Item $file -ErrorAction SilentlyContinue }
    Start-Sleep 2
    if ($kind -eq 'ps') { & "$tools\kyty_input.ps1" -WaitMs 100 -Name ("sweep_{0:d4}_base" -f (++$i)) | Out-Null }
}
Remove-Item $ps, $cs -ErrorAction SilentlyContinue
Start-Sleep 2
& "$tools\kyty_input.ps1" -WaitMs 100 -Name 'sweep_9999_base' | Out-Null
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_sweep_full.txt" -Force
Set-Content -Path "$tools\sweep_targets.txt" -Value $i -Encoding ascii
