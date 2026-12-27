# 12-26: soak of the lanes preset: -Boots gameplay boots with KYTY_LANES=1 (title, three key presses, the level's load,
# 45 s settle, 20 s measured), stops at the first boot that does not come through (stall, time limit, fatal line, exit).
#   run_lanes_soak.ps1 -Boots 6 -Name ls [-Env A=1,B=2]
param([int]$Boots = 6, [string]$Name = 'ls', [string[]]$Env = @())
$tools = 'C:\Dev\kyty_tools'
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | Remove-Item -ErrorAction SilentlyContinue
$names = @('KYTY_LANES', 'KYTY_BREADCRUMBS')
$env:KYTY_LANES = '1'
$env:KYTY_BREADCRUMBS = '1'
foreach ($pair in $Env) { $n, $v = $pair -split '=', 2; Set-Item "env:$n" $v; $names += $n }
$good = 0
try {
    for ($n = 1; $n -le $Boots; $n++) {
        $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_$n" -Game -Seconds 20 -Off -LimitSeconds 900
        $text = ($out | Out-String)
        $line = ($out | Select-String -Pattern ' game: ' | Select-Object -First 1).Line
        $bad  = ($out | Select-String -Pattern 'TIME LIMIT|stall recorded|emulator exited|emulator error|no title').Line
        $fatal = if ($text -match 'fatal: (\d+)') { [int]$Matches[1] } else { -1 }
        Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_${Name}_$n.txt" -Force -ErrorAction SilentlyContinue
        $handed = (Select-String -Path "$tools\bench_log_${Name}_$n.txt" -Pattern 'download hand-over 2s: (\d+) downloads' | Select-Object -Last 1).Matches | ForEach-Object { $_.Groups[1].Value }
        "boot ${n}: " + $(if ($line) { $line.Substring(0, [Math]::Min(110, $line.Length)) } else { 'NO GAMEPLAY LINE' }) + "; fatal $fatal; handed over (last 2 s) $handed" + $(if ($bad) { "; $bad" } else { '' })
        if ($bad -or $fatal -ne 0 -or -not $line) { "STOPPED at boot $n"; break }
        $good++
    }
} finally {
    foreach ($n in $names) { Remove-Item "env:$n" -ErrorAction SilentlyContinue }
}
"$good of $Boots boots came through"
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | ForEach-Object { "LEFTOVER $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
