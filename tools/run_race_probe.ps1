# 12-26: boots the installed emulator with the lanes preset and KYTY_DIAG_ROUTE_RACE=<Mode>, watches it for -Seconds and
# says whether it still makes progress (frame counter + host ticks). On a stand-still: all thread stacks (sampler\dump.exe).
#   run_race_probe.ps1 -Mode 1 -Seconds 240 [-Name rp1]
param([int]$Mode = 1, [int]$Seconds = 240, [string]$Name = 'rp1')
$tools = 'C:\Dev\kyty_tools'
$log   = 'C:\Dev\kyty_play.txt'
$env:KYTY_LANES = '1'
$env:KYTY_DIAG_ROUTE_RACE = "$Mode"
& "$tools\gpuclock\gpuclock.exe" set 2850 | Out-Null
try {
    $job = Start-Job -ScriptBlock { & C:\Dev\kyty_tools\start_title.ps1 }
    $deadline = (Get-Date).AddSeconds($Seconds)
    $lastFrame = -1; $lastChange = Get-Date; $stuck = $false
    while ((Get-Date) -lt $deadline) {
        Start-Sleep 5
        $p = Get-Process kyty_emulator -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
        if (-not $p) { continue }
        $frame = if ($p.MainWindowTitle -match 'frame: (\d+)') { [int]$Matches[1] } else { 0 }
        $ticks = 0
        $beat = Get-Content $log -Tail 400 -ErrorAction SilentlyContinue | Where-Object { $_ -match 'gpu heartbeat:.*host ticks: (\d+) submitted' } | Select-Object -Last 1
        if ($beat -and $beat -match 'host ticks: (\d+) submitted') { $ticks = [int64]$Matches[1] }
        $key = "$frame/$ticks"
        if ($key -ne $lastFrame) { $lastFrame = $key; $lastChange = Get-Date }
        if (((Get-Date) - $lastChange).TotalSeconds -ge 40 -and $ticks -gt 0) { $stuck = $true; break }
    }
    $p = Get-Process kyty_emulator -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
    if ($p) { "window: " + $p.MainWindowTitle.Substring([Math]::Max(0, $p.MainWindowTitle.Length - 40)) }
    "progress key (frame/ticks): $lastFrame; " + $(if ($stuck) { "STAND-STILL for 40 s" } else { "still moving at the end" })
    (Get-Content $log -Tail 600 -ErrorAction SilentlyContinue | Where-Object { $_ -match 'gpu heartbeat:' } | Select-Object -Last 2) | ForEach-Object { $_.Substring(0, [Math]::Min(170, $_.Length)) }
    "fatal lines: " + @(Select-String -Path $log -Pattern 'Fatal Error|Error ---|DeviceLost').Count
    if ($stuck -and $p) {
        & "$tools\sampler\dump.exe" $p.Id 'C:\Dev\KytyPS5\_Build\windows\install' 2>&1 | Out-File -Encoding utf8 "$tools\deadlock_$Name.txt"
        "stacks: $tools\deadlock_$Name.txt"
    }
    Copy-Item $log "$tools\bench_log_${Name}_probe.txt" -Force -ErrorAction SilentlyContinue
} finally {
    Get-Process kyty_emulator -ErrorAction SilentlyContinue | Stop-Process -Force
    Stop-Job $job -ErrorAction SilentlyContinue; Remove-Job $job -Force -ErrorAction SilentlyContinue
    Remove-Item env:KYTY_LANES, env:KYTY_DIAG_ROUTE_RACE -ErrorAction SilentlyContinue
}
& "$tools\gpuclock\gpuclock.exe" get
