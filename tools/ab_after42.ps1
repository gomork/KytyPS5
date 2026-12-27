# Thread split soak: strict turns, conflict ordering and the census-wait hand-over ON for 8 minutes of gameplay,
# a screenshot every 2 minutes. Start-up switches must exist before the boot.
$ov = 'C:\Dev\kyty_threadsplit_overlap'
$f  = 'C:\Dev\kyty_threadsplit_pause'
New-Item -ItemType File -Path $ov -Force | Out-Null
New-Item -ItemType File -Path $f -Force | Out-Null
for ($i = 1; $i -le 4; $i++) {
    Start-Sleep 120
    & C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "split_soak_$i" | Out-Null
}
Remove-Item $f, $ov -ErrorAction SilentlyContinue
Start-Sleep 3
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_splitsoak.txt -Force
