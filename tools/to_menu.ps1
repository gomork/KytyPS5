# Boot -> title -> one Cross press -> main menu ("Continue Game"). Leaves the emulator there.
$tools = 'C:\Dev\kyty_tools'
& "$tools\gpuclock\gpuclock.exe" set 2850 | Out-Null
& "$tools\start_title.ps1"
if ($LASTEXITCODE -ne 0) { "no title"; exit 1 }
# The title can sit at 0 fps (compiling) and drop inputs: wait until it renders steadily.
$good = 0
$start = Get-Date
while (((Get-Date) - $start).TotalMinutes -lt 40 -and $good -lt 4) {
    Start-Sleep 15
    $t = (Get-Process kyty_emulator | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1).MainWindowTitle
    if ($t -match 'fps: (\d+)' -and [int]$Matches[1] -gt 2) { $good++ } else { $good = 0 }
}
& "$tools\kyty_input.ps1" -Keys J -HoldMs 2000 -WaitMs 20000 -Name menu_enter
"at menu " + (Get-Date -Format HH:mm:ss)
