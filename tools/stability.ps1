# N boots through the level load into gameplay; per boot: ok / error text / hang shader. Env vars set by the
# caller are inherited (e.g. KYTY_CLOCK_SYNC=0). Leaves no emulator running.
param([int]$Boots = 5, [string]$Tag = 'stab', [int]$Minutes = 5)
$log = 'C:\Dev\kyty_play.txt'
$out = "C:\Dev\kyty_tools\stability_$Tag.txt"
"start $(Get-Date -Format HH:mm:ss) boots=$Boots env CLOCK_SYNC=$env:KYTY_CLOCK_SYNC AUDIO_SPEED=$env:KYTY_AUDIO_SPEED" | Out-File $out
foreach ($i in 1..$Boots) {
    powershell -NoProfile -ExecutionPolicy Bypass -File C:\Dev\kyty_tools\play_test.ps1 -Minutes $Minutes -Tag "${Tag}$i" | Out-Null
    $err = Select-String -Path $log -Pattern '--- (Fatal )?Error ---' -Context 0,1 | Select-Object -Last 1
    $crumb = Select-String -Path $log -Pattern 'started and not finished' -Context 0,1 | Select-Object -Last 1
    $title = (Get-Process kyty_emulator -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1).MainWindowTitle -replace '.*frame', 'frame'
    $result = if ($err) { "ERROR " + $err.Context.PostContext[0] + $(if ($crumb) { " | " + $crumb.Context.PostContext[0].Trim() } else { '' }) } else { "ok $title" }
    "boot $i $(Get-Date -Format HH:mm:ss): $result" | Out-File $out -Append
    Copy-Item $log "C:\Dev\kyty_play_${Tag}$i.txt" -Force
    Get-Process kyty_emulator -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep 3
}
"done $(Get-Date -Format HH:mm:ss)" | Out-File $out -Append
