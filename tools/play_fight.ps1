# Boot -> title -> Continue -> wait until gameplay runs (fps > 0 for 3 checks after frame 3000) -> fight.ps1.
param([int]$Rounds = 12, [string]$Tag = 'pf', [switch]$AtTitle)
$tools = 'C:\Dev\kyty_tools'
$log   = 'C:\Dev\kyty_play.txt'
& "$tools\gpuclock\gpuclock.exe" set 2850 | Out-Null
if (-not $AtTitle) {
    & "$tools\start_title.ps1"
    if ($LASTEXITCODE -ne 0) { "no title"; exit 1 }
    Start-Sleep -Seconds 60
}
& "$tools\kyty_input.ps1" -Keys J -HoldMs 3000 -WaitMs 30000 -Name "${Tag}_slots" | Out-Null
& "$tools\kyty_input.ps1" -Keys J -HoldMs 3000 -WaitMs 30000 -Name "${Tag}_menu" | Out-Null
& "$tools\kyty_input.ps1" -Keys J -HoldMs 3000 -WaitMs 5000 -Name "${Tag}_continue" | Out-Null
"continue pressed " + (Get-Date -Format HH:mm:ss)
$good = 0
$start = Get-Date
while (((Get-Date) - $start).TotalMinutes -lt 60 -and $good -lt 3) {
    Start-Sleep 20
    if ((Select-String -Path $log -Pattern '--- (Fatal )?Error ---' -Quiet) -or -not (Get-Process kyty_emulator -ErrorAction SilentlyContinue)) {
        "stopped while loading:"; Select-String -Path $log -Pattern '--- (Fatal )?Error ---' -Context 0,3 | Select-Object -Last 1 | ForEach-Object { $_.Context.PostContext }; exit 4
    }
    $t = (Get-Process kyty_emulator | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1).MainWindowTitle
    if ($t -match 'frame: (\d+), fps: (\d+)' -and [int]$Matches[1] -gt 2000 -and [int]$Matches[2] -gt 0) { $good++ } else { $good = 0 }
}
"gameplay " + (Get-Date -Format HH:mm:ss)
& "$tools\fight.ps1" -Rounds $Rounds -Tag $Tag
