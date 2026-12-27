# 12-23: build, then a title boot WITHOUT the shader cache (so the named shaders are translated in this boot)
# with KYTY_DIAG_READER set: prints "[diag] store ..." for each of their stores. Stops its emulator.
param([string]$Hashes = 'fb3ca6c727da6121,d5009f68789143e6,a19405f3da6f63be,0f28200e45df66db')
$tools = 'C:\Dev\kyty_tools'
& "$tools\build_main.ps1" *> $null
if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 12 | ForEach-Object { $_.Line }; exit 1 }
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\rtbuf3.exe" -Force
$env:KYTY_DIAG_READER = $Hashes
& "$tools\gpuclock\gpuclock.exe" set 2850 | Out-Null
$job = Start-Job -ScriptBlock { & C:\Dev\kyty_tools\start_title_nocache.ps1 }
if (-not (Wait-Job $job -Timeout 2400)) { 'TIME LIMIT'; Stop-Job $job }
Receive-Job $job; Remove-Job $job -Force
Start-Sleep 30
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_stores.txt" -Force
Get-Process kyty_emulator -ErrorAction SilentlyContinue | Stop-Process -Force
$env:KYTY_DIAG_READER = $null
(Select-String -Path "$tools\bench_log_stores.txt" -Pattern '^\[diag\] store ').Line | Sort-Object -Unique | Select-Object -First 80
(Select-String -Path "$tools\bench_log_stores.txt" -Pattern 'Fatal Error|Error ---|DeviceLost').Count
& "$tools\gpuclock\gpuclock.exe" get
