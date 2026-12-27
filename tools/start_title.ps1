# Normal settings: start the emulator and wait for the title (frame > 1250, fps > 0). Leaves it running.
$install = 'C:\Dev\KytyPS5\_Build\windows\install'
$log = 'C:\Dev\kyty_play.txt'
Get-Process kyty_emulator -ErrorAction SilentlyContinue | Stop-Process -Force -Confirm:$false
Start-Sleep -Seconds 3
Remove-Item $log -Force -ErrorAction SilentlyContinue
$cmd = "/c cd /d $install && $install\kyty_emulator.exe --game C:\Games\Wolverine\PPSA03671-app0 --amd-cpu --shader-cache --readback-linear-images --readback-tiled-images --readback-storage-images --sync-raw-image-buffers > $log 2>&1"
Start-Process -FilePath cmd.exe -ArgumentList $cmd -WindowStyle Hidden
$start = Get-Date
while (((Get-Date) - $start).TotalMinutes -lt 45) {
    Start-Sleep -Seconds 5
    if ((Test-Path $log) -and (Select-String -Path $log -Pattern '--- Error ---' -SimpleMatch -Quiet)) { "error"; exit 4 }
    $p = Get-Process kyty_emulator -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
    if ($p -and $p.MainWindowTitle -match 'frame: (\d+), fps: (\d+)' -and [int]$Matches[1] -gt 1250) {
        "title after $([int]((Get-Date) - $start).TotalSeconds) s (frame $($Matches[1]))"; exit 0
    }
}
"no title within 45 min"; exit 1
