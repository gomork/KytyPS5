# One full profile-guided-optimization cycle for the pipelined configuration (all three pipeline switches on
# during training): instrumented build -> training run in gameplay -> optimized build; also a ThinLTO + AVX2
# build without a profile, to tell the two effects apart. Results: exe\pgogen2.exe, exe\pgo2.exe, exe\lto2.exe.
param([int]$Minutes = 3)
$tools = 'C:\Dev\kyty_tools'
$base  = '/clang:-march=x86-64-v3 /clang:-ffp-contract=off'
$switches = @('kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on')
"== instrumented build"
& "$tools\build_variant.ps1" -Name pgogen -Flags "$base /clang:-fprofile-generate /DKYTY_PGO_DUMP" -Lto thin
if (-not (Test-Path C:\Dev\KytyPS5\_Build\windows_pgogen\kyty_emulator.exe)) { 'no instrumented binary'; exit 1 }
Copy-Item C:\Dev\KytyPS5\_Build\windows_pgogen\kyty_emulator.exe "$tools\exe\pgogen2.exe" -Force
"== training"
$switches | ForEach-Object { New-Item -ItemType File -Path "C:\Dev\$_" -Force | Out-Null }
try { & "$tools\pgo_train.ps1" -Exe "$tools\exe\pgogen2.exe" -Minutes $Minutes }
finally {
    $switches | ForEach-Object { Remove-Item "C:\Dev\$_" -ErrorAction SilentlyContinue }
    Get-Process kyty_emulator -ErrorAction SilentlyContinue | Stop-Process -Force
}
Select-String -Path C:\Dev\kyty_play.txt -Pattern '^\[pipeline\]|^\[record\]' | Select-Object -First 3 | ForEach-Object { $_.Line }
"== optimized build"
& "$tools\build_variant.ps1" -Name pgo -Flags "$base /clang:-fprofile-use=C:/Dev/kyty_tools/pgo/kyty.profdata -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date -Wno-backend-plugin" -Lto thin
Copy-Item C:\Dev\KytyPS5\_Build\windows_pgo\kyty_emulator.exe "$tools\exe\pgo2.exe" -Force
"== ThinLTO + AVX2 build without a profile"
& "$tools\build_variant.ps1" -Name lto -Flags $base -Lto thin
Copy-Item C:\Dev\KytyPS5\_Build\windows_lto\kyty_emulator.exe "$tools\exe\lto2.exe" -Force
Get-ChildItem "$tools\exe\pgogen2.exe", "$tools\exe\pgo2.exe", "$tools\exe\lto2.exe" | ForEach-Object { "{0} {1:N0} bytes {2}" -f $_.Name, $_.Length, $_.LastWriteTime.ToString('HH:mm') }
& "$tools\gpuclock\gpuclock.exe" get
