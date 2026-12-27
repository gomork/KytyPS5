$vs  = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath
$bat = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
Set-Location C:\Dev\kyty_tools\sampler
cmd /c "`"$bat`" >nul 2>nul && cl /nologo /O2 /EHsc /std:c++20 /Fe:sampler_only.exe /Fo:sampler_only.obj sampler_only.cpp" 2>&1 | Select-Object -Last 8
"exit $LASTEXITCODE"
