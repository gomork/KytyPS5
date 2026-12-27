# 12-24: boots the installed build to gameplay again and again until the load stall is caught (stall_watch.ps1 in
# rec_boot.ps1 records it: stall_<tag>.txt, bench_log_<tag>_STALL_full.txt with the emulator's label history).
# -Mode address = the by-address switches (4 of 12 boots stalled so), chainpar = default programs + kyty_chainpar_on,
# plain = pipeline switches only. Stops at the first stall. -Env 'NAME=value',...
param([int]$Boots = 6, [string]$Name = 'hunt', [string]$Mode = 'address', [string[]]$Env = @())
$tools = 'C:\Dev\kyty_tools'
$sw    = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on'
if ($Mode -eq 'address')  { $sw += 'kyty_rtbuf_on', 'kyty_rtbufw_on', 'kyty_window_nowait_on' }
if ($Mode -eq 'chainpar') { $sw += 'kyty_chainpar_on' }
Remove-Item C:\Dev\kyty_rtbuf_on, C:\Dev\kyty_rtbufw_on, C:\Dev\kyty_window_nowait_on, C:\Dev\kyty_rtbuf_pause, C:\Dev\kyty_chainpar_on -ErrorAction SilentlyContinue
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
$names = @()
foreach ($pair in $Env) { $n, $v = $pair -split '=', 2; Set-Item "env:$n" $v; $names += $n }
$env:KYTY_BREADCRUMBS = '1'
try {
    for ($i = 1; $i -le $Boots; $i++) {
        $tag = "${Name}$i"
        $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${tag}_game" -Game -Seconds 5 -Switches $sw -LimitSeconds 1000
        $line = ($out | Select-String -Pattern "^${tag}_game game:|TIME LIMIT|stall recorded|emulator exited|no title|fatal: [1-9]").Line -join ' | '
        "$(Get-Date -Format HH:mm) $Mode #${i}: " + $line.Substring(0, [Math]::Min(200, $line.Length))
        if ($line -match 'stall recorded|TIME LIMIT|emulator exited|no title') { break }
    }
} finally {
    $env:KYTY_BREADCRUMBS = $null
    foreach ($n in $names) { Remove-Item "env:$n" -ErrorAction SilentlyContinue }
    Remove-Item C:\Dev\kyty_rtbuf_on, C:\Dev\kyty_rtbufw_on, C:\Dev\kyty_window_nowait_on, C:\Dev\kyty_chainpar_on -ErrorAction SilentlyContinue
}
& "$tools\gpuclock\gpuclock.exe" get
