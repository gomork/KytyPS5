# Overlap sizing with the list of undeclared recorders in graphics buffers (files kyty_overlap_measure +
# kyty_queue2_reasons) for 30 s in gameplay; keeps the log.
$f = 'C:\Dev\kyty_overlap_measure'
$r = 'C:\Dev\kyty_queue2_reasons'
New-Item -ItemType File -Path $f -Force | Out-Null
New-Item -ItemType File -Path $r -Force | Out-Null
Start-Sleep 30
Remove-Item $f -ErrorAction SilentlyContinue
Remove-Item $r -ErrorAction SilentlyContinue
Start-Sleep 4
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_overlap.txt -Force
