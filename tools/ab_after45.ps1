# Thread split soak, everything that gains ON: strict turns, conflict ordering, census + fault-download + walker
# hand-over, 10 minutes of gameplay, a screenshot every 2 minutes. Start-up switches must exist before the boot.
$files = 'C:\Dev\kyty_threadsplit_overlap', 'C:\Dev\kyty_threadsplit_pause', 'C:\Dev\kyty_threadsplit_pause_dl', 'C:\Dev\kyty_threadsplit_pause_walk'
foreach ($f in $files) { New-Item -ItemType File -Path $f -Force | Out-Null }
for ($i = 1; $i -le 5; $i++) {
    Start-Sleep 120
    & C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "split_soak2_$i" | Out-Null
}
Remove-Item $files -ErrorAction SilentlyContinue
Start-Sleep 3
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_splitsoak2.txt -Force
