# Builds the main tree and, only if the build succeeded, benchmarks it: build_bench.ps1 -Tag x [bench_exe.ps1 args].
param([string]$Tag, [int]$Seconds = 40, [string[]]$Focus = @(), [string]$After = '')
& C:\Dev\kyty_tools\build_main.ps1
if ($LASTEXITCODE -ne 0) { "BUILD FAILED - no boot"; exit 1 }
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "C:\Dev\kyty_tools\exe\$Tag.exe" -Force
& C:\Dev\kyty_tools\bench_exe.ps1 -Exe "C:\Dev\kyty_tools\exe\$Tag.exe" -Tag $Tag -Game -Seconds $Seconds -Focus $Focus -After $After
