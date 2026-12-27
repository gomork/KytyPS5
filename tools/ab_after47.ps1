# Thread split: reproduce the stall seen with kyty_threadsplit_prio in gameplay and dump all thread stacks.
$on = 'C:\Dev\kyty_threadsplit_overlap', 'C:\Dev\kyty_threadsplit_pause', 'C:\Dev\kyty_threadsplit_pause_dl', 'C:\Dev\kyty_threadsplit_pause_walk', 'C:\Dev\kyty_threadsplit_prio'
foreach ($x in $on) { New-Item -ItemType File -Path $x -Force | Out-Null }
function Frame { [int][regex]::Match((Get-Process kyty_emulator | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1).MainWindowTitle, 'frame: (\d+)').Groups[1].Value }
$last = Frame; $same = 0; $stalled = $false
for ($i = 0; $i -lt 240; $i++) {
    Start-Sleep 3
    $now = Frame
    if ($now -eq $last) { $same++ } else { $same = 0; $last = $now }
    if ($same -ge 4) { $stalled = $true; break }
}
"stalled: $stalled at frame $last after $($i * 3) s"
if ($stalled) {
    $p = (Get-Process kyty_emulator | Select-Object -First 1).Id
    & C:\Dev\kyty_tools\sampler\dump.exe $p 'C:\Dev\KytyPS5\_Build\windows\install' 2>&1 | Out-File -Encoding utf8 C:\Dev\kyty_tools\sampler\dump_prio_stall.txt
}
Remove-Item $on -ErrorAction SilentlyContinue
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_splitprio_stall.txt -Force
