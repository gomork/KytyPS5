# Boot to the title and take a screenshot every $Every seconds, $Count times, once it renders steadily.
param([int]$Count = 12, [int]$Every = 20, [string]$Tag = 'title')
$tools = 'C:\Dev\kyty_tools'
& "$tools\gpuclock\gpuclock.exe" set 2850 | Out-Null
& "$tools\start_title.ps1"
if ($LASTEXITCODE -ne 0) { "no title"; exit 1 }
$good = 0
$start = Get-Date
while (((Get-Date) - $start).TotalMinutes -lt 40 -and $good -lt 3) {
    Start-Sleep 15
    $t = (Get-Process kyty_emulator | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1).MainWindowTitle
    if ($t -match 'fps: (\d+)' -and [int]$Matches[1] -gt 2) { $good++ } else { $good = 0 }
}
foreach ($i in 1..$Count) {
    & "$tools\kyty_input.ps1" -WaitMs 100 -Name "${Tag}_$i"
    Start-Sleep $Every
}
"done"
