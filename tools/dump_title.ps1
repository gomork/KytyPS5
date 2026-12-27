# Title boot WITHOUT the shader cache so that KYTY_DIAG_DUMP_HASH dumps the named programs' SPIR-V to
# install\_diag; stops the emulator it started.  dump_title.ps1 -Hashes fb3ca6c727da6121[,..]
param([string]$Hashes)
$env:KYTY_DIAG_DUMP_HASH = $Hashes
& C:\Dev\kyty_tools\gpuclock\gpuclock.exe set 2850 | Out-Null
& C:\Dev\kyty_tools\start_title_nocache.ps1
Start-Sleep 20
Copy-Item C:\Dev\kyty_play.txt C:\Dev\kyty_tools\bench_log_dumptitle.txt -Force
Get-Process kyty_emulator -ErrorAction SilentlyContinue | Stop-Process -Force
$env:KYTY_DIAG_DUMP_HASH = $null
Get-ChildItem C:\Dev\KytyPS5\_Build\windows\install\_diag | Where-Object { $_.LastWriteTime -gt (Get-Date).AddMinutes(-40) } | Select-Object Name, Length | Format-Table -AutoSize
