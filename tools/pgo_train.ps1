# Profile-guided optimization, training run: installs the instrumented binary, plays into gameplay,
# stands and walks for $Minutes, has the emulator write its profile (file C:\Dev\kyty_pgo_dump, see
# CommandProcessor::Flip under KYTY_PGO_DUMP) and merges it to C:\Dev\kyty_tools\pgo\kyty.profdata.
param([string]$Exe = 'C:\Dev\kyty_tools\exe\pgogen.exe', [int]$Minutes = 4)
$tools   = 'C:\Dev\kyty_tools'
$install = 'C:\Dev\KytyPS5\_Build\windows\install'
$log     = 'C:\Dev\kyty_play.txt'
$pgo     = "$tools\pgo"
New-Item -ItemType Directory -Force $pgo | Out-Null
Remove-Item "$pgo\*.profraw" -ErrorAction SilentlyContinue
Remove-Item 'C:\Dev\kyty_pgo_dump' -ErrorAction SilentlyContinue
Get-Process kyty_emulator -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep 2
Copy-Item $Exe "$install\kyty_emulator.exe" -Force
$env:KYTY_AUDIO_SPEED  = '1'
$env:LLVM_PROFILE_FILE = "$pgo\kyty_%p.profraw"
& "$tools\gpuclock\gpuclock.exe" set 2850 | Out-Null
& "$tools\start_title.ps1" | Out-Null
if ($LASTEXITCODE -ne 0) { 'no title'; exit 1 }
function Frame { [int][regex]::Match((Get-Process kyty_emulator | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1).MainWindowTitle, 'frame: (\d+)').Groups[1].Value }
Start-Sleep 60
& "$tools\kyty_input.ps1" -Keys J -HoldMs 3000 -WaitMs 30000 -Name 'pgo_slots' | Out-Null
& "$tools\kyty_input.ps1" -Keys J -HoldMs 3000 -WaitMs 30000 -Name 'pgo_menu' | Out-Null
& "$tools\kyty_input.ps1" -Keys J -HoldMs 3000 -WaitMs 5000 -Name 'pgo_continue' | Out-Null
$deadline = (Get-Date).AddMinutes(40)
while ((Get-Date) -lt $deadline) {
    Start-Sleep 10
    if (-not (Get-Process kyty_emulator -ErrorAction SilentlyContinue)) { 'emulator exited'; exit 2 }
    if ((Frame) -gt 4800) { break }
}
"gameplay at frame $(Frame) $(Get-Date -Format HH:mm:ss)"
$end = (Get-Date).AddMinutes($Minutes)
while ((Get-Date) -lt $end) {
    Start-Sleep 25
    & "$tools\kyty_input.ps1" -Keys W -HoldMs 3000 -WaitMs 500 -Name 'pgo_walk' | Out-Null
}
"training done at frame $(Frame) $(Get-Date -Format HH:mm:ss)"
New-Item -ItemType File 'C:\Dev\kyty_pgo_dump' -Force | Out-Null
foreach ($i in 1..90) {
    Start-Sleep 2
    if (Select-String -Path $log -Pattern '\[pgo\] profile written' -Quiet) { break }
}
(Select-String -Path $log -Pattern '\[pgo\] profile written' | Select-Object -Last 1).Line
Get-Process kyty_emulator -ErrorAction SilentlyContinue | Stop-Process -Force
$env:LLVM_PROFILE_FILE = $null
$raw = Get-ChildItem "$pgo\*.profraw"
$raw | ForEach-Object { "{0} {1:N0} bytes" -f $_.Name, $_.Length }
$profdata = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\2022\BuildTools\VC\Tools\Llvm\x64\bin\llvm-profdata.exe"
& $profdata merge -o "$pgo\kyty.profdata" $raw.FullName
"{0:N0} bytes merged" -f (Get-Item "$pgo\kyty.profdata").Length
