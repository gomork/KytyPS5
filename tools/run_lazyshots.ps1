# 12-24: build, then one gameplay boot with screenshots in the lazy-readback states (ab_after_lazyshots.ps1).
param([string]$Name = 'lzs1', [switch]$NoBuild, [string[]]$Env = @(), [string[]]$Files = @())   # -Files: switch files in C:\Dev present from the start
$tools = 'C:\Dev\kyty_tools'
if (-not $NoBuild) {
    & "$tools\build_main.ps1" *> $null
    if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
}
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | Remove-Item -ErrorAction SilentlyContinue
$Files | ForEach-Object { New-Item -ItemType File -Path "C:\Dev\$_" -Force | Out-Null }
$names = @()
foreach ($pair in $Env) { $n, $v = $pair -split '=', 2; Set-Item "env:$n" $v; $names += $n }
$env:KYTY_BREADCRUMBS = '1'
try {
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 20 -Off -After "$tools\ab_after_lazyshots.ps1" -LimitSeconds 1500
    ($out | Select-String -Pattern 'game:|record lines|fatal:|TIME LIMIT|stall recorded|emulator exited').Line
} finally {
    $env:KYTY_BREADCRUMBS = $null
    foreach ($n in $names) { Remove-Item "env:$n" -ErrorAction SilentlyContinue }
    Remove-Item C:\Dev\kyty_lazyreadback_off, C:\Dev\kyty_lazywindows_off -ErrorAction SilentlyContinue
    $Files | ForEach-Object { Remove-Item "C:\Dev\$_" -ErrorAction SilentlyContinue }
}
Get-ChildItem C:\Dev\KytyPS5\_diag_screens -Filter 'lazyshot_*' | Sort-Object LastWriteTime | Select-Object -Last 7 | ForEach-Object { $_.Name }
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | ForEach-Object { "LEFTOVER $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
