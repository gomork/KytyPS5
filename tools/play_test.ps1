# Title -> hold Cross (title -> save slots -> Continue), then a screenshot + fps + key diag lines every
# minute for up to $Minutes, stopping on an emulator error or exit. Leaves the emulator running.
param([int]$Minutes = 30, [string]$Tag = 'play', [switch]$AtTitle)
$old = 'C:\Dev\kyty_tools'
$sp  = 'C:\Dev\kyty_tools'
$log = 'C:\Dev\kyty_play.txt'
& "$sp\gpuclock\gpuclock.exe" set 2850 | Out-Null
if ($LASTEXITCODE -ne 0) { "GPU clock not set"; exit 2 }
if (-not $AtTitle) {
    & "$old\start_title.ps1"
    if ($LASTEXITCODE -ne 0) { "no title"; exit 1 }
    Start-Sleep -Seconds 60
} # the title can appear at 0 fps and drop inputs
& "$old\kyty_input.ps1" -Keys J -HoldMs 3000 -WaitMs 30000 -Name "${Tag}_slots"
& "$old\kyty_input.ps1" -Keys J -HoldMs 3000 -WaitMs 30000 -Name "${Tag}_menu"
& "$old\kyty_input.ps1" -Keys J -HoldMs 3000 -WaitMs 5000 -Name "${Tag}_continue"
"continue pressed " + (Get-Date -Format HH:mm:ss)
foreach ($i in 1..$Minutes) {
    Start-Sleep -Seconds 55
    if ((Select-String -Path $log -Pattern '--- (Fatal )?Error ---' -Quiet) -or -not (Get-Process kyty_emulator -ErrorAction SilentlyContinue)) {
        "stopped at minute ${i}:"
        Select-String -Path $log -Pattern '--- (Fatal )?Error ---' -Context 0,3 | Select-Object -Last 1 | ForEach-Object { $_.Context.PostContext }
        exit 4
    }
    & "$old\kyty_input.ps1" -WaitMs 200 -Name "${Tag}_m$i"
    "minute $i " + (Get-Date -Format HH:mm:ss) + ' ' + ((Get-Process kyty_emulator | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1).MainWindowTitle -replace '.*frame', 'frame')
    $tail = Get-Content $log -Tail 400
    foreach ($pattern in 'frame breakdown 2s', 'audio pacing', 'gpu compute time', 'memory: ', 'fault latency 2s') {
        ($tail | Select-String $pattern | Select-Object -Last 1).Line
    }
}
"done"
