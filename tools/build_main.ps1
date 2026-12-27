# Builds and installs the main tree (_Build\windows). Log: build_main.log. Prints the exit code and the last lines.
$src = 'C:\Dev\KytyPS5'
$log = 'C:\Dev\kyty_tools\build_main.log'
$vs  = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath
$bat = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
$start = Get-Date
cmd /c "`"$bat`" >nul 2>nul && cmake --build $src\_Build\windows --target launcher && cmake --install $src\_Build\windows --prefix $src\_Build\windows\install" > $log 2>&1
$code = $LASTEXITCODE
"exit $code after {0:N0} s" -f ((Get-Date) - $start).TotalSeconds
Select-String -Path $log -Pattern 'error|FAILED' | Select-Object -First 30 | ForEach-Object { $_.Line }
Get-Item "$src\_Build\windows\install\kyty_emulator.exe" | ForEach-Object { "{0} {1}" -f $_.Length, $_.LastWriteTime.ToString('HH:mm:ss') }
exit $code
