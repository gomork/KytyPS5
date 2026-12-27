# Thread split hunt, only in the scene variant that faulted (about 43k call-table rows when gameplay starts):
# other variants are skipped at once. In it: everything on INCLUDING the give-way experiment
# (kyty_threadsplit_prio) for 6 minutes without toggling. For hunt_stall.ps1 (-StopFile hunt_enough.txt):
# after two runs in the variant the stop file is written.
$rows = 0
$m = Select-String -Path C:\Dev\kyty_play.txt -Pattern 'rows \(\d+ bytes of \d+\), (\d+) used' | Select-Object -Last 2
foreach ($x in $m) { $r = [int]$x.Matches[0].Groups[1].Value; if ($r -gt $rows) { $rows = $r } }
"variant gate: $rows rows"
if ($rows -lt 38000 -or $rows -gt 48000) {
    "variant skipped"
    Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_splitprio.txt -Force
    Set-Content -Path C:\Dev\kyty_tools\ab_marks_split.txt -Value '' -Encoding ascii
    return
}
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
$done = 1
if (Test-Path C:\Dev\kyty_tools\hunt_variant_runs.txt) { $done = [int](Get-Content C:\Dev\kyty_tools\hunt_variant_runs.txt) + 1 }
Set-Content -Path C:\Dev\kyty_tools\hunt_variant_runs.txt -Value $done -Encoding ascii
"runs in the variant so far: $done"
if ($done -ge 2) { Set-Content -Path C:\Dev\kyty_tools\hunt_enough.txt -Value 'enough' -Encoding ascii }
