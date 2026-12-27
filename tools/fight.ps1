# In gameplay at the Leap Attack prompt: L2 + Triangle, then Square (light attack) taps while holding
# the left stick forward, a screenshot every round, stopping on an emulator error or exit.
param([int]$Rounds = 20, [string]$Tag = 'fight')
$tools = 'C:\Dev\kyty_tools'
$log   = 'C:\Dev\kyty_play.txt'
& "$tools\combo.ps1" -Hold 0x5A -Tap 0x49 -HoldMs 1500 -WaitMs 20000 -Name "${Tag}_leap" | Out-Null
foreach ($i in 1..$Rounds) {
    if ((Select-String -Path $log -Pattern '--- (Fatal )?Error ---' -Quiet) -or -not (Get-Process kyty_emulator -ErrorAction SilentlyContinue)) {
        "stopped at round ${i}:"
        Select-String -Path $log -Pattern '--- (Fatal )?Error ---' -Context 0,3 | Select-Object -Last 1 | ForEach-Object { $_.Context.PostContext }
        exit 4
    }
    & "$tools\combo.ps1" -Hold 0x57 -Tap 0x4B -HoldMs 800 -WaitMs 15000 -Name "${Tag}_r$i" | Out-Null
    $title = (Get-Process kyty_emulator | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1).MainWindowTitle -replace '.*frame', 'frame'
    "round $i " + (Get-Date -Format HH:mm:ss) + " $title"
}
"done"
