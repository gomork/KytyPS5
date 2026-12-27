# Thread split hunt: everything on INCLUDING the give-way experiment (kyty_threadsplit_prio) for 6 minutes of
# gameplay without toggling, so both command buffers hold work as much as possible. For hunt_stall.ps1.
$on = 'C:\Dev\kyty_threadsplit_overlap', 'C:\Dev\kyty_threadsplit_pause', 'C:\Dev\kyty_threadsplit_pause_dl', 'C:\Dev\kyty_threadsplit_pause_walk', 'C:\Dev\kyty_threadsplit_prio'
foreach ($x in $on) { New-Item -ItemType File -Path $x -Force | Out-Null }
function Frame { [int][regex]::Match((Get-Process kyty_emulator | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1).MainWindowTitle, 'frame: (\d+)').Groups[1].Value }
$last = Frame; $same = 0
for ($i = 0; $i -lt 120; $i++) {
    Start-Sleep 3
    if (-not (Get-Process kyty_emulator -ErrorAction SilentlyContinue)) { "emulator gone after $($i * 3) s"; break }
    $now = Frame
    if ($now -eq $last) { $same++ } else { $same = 0; $last = $now }
    if ($same -ge 8) { "frame counter stopped at $last after $($i * 3) s"; break }
}
Remove-Item $on -ErrorAction SilentlyContinue
Start-Sleep 2
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_splitprio.txt -Force
Set-Content -Path C:\Dev\kyty_tools\ab_marks_split.txt -Value '' -Encoding ascii
