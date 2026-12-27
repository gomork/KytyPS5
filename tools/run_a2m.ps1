# 12-24: alpha-to-mask at the title: build (unless -NoBuild), one title boot with KYTY_DIAG_A2M=1 and the
# screenshots of a2m_after.ps1. -Env 'NAME=value',...
param([string]$Name = 'a2m1', [switch]$NoBuild, [string[]]$Env = @(), [string]$After = 'C:\Dev\kyty_tools\a2m_after.ps1')
$tools = 'C:\Dev\kyty_tools'
if (-not $NoBuild) {
    & "$tools\build_main.ps1" *> $null
    if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
}
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | Remove-Item -ErrorAction SilentlyContinue
$names = @('KYTY_DIAG_A2M'); $env:KYTY_DIAG_A2M = '1'
foreach ($pair in $Env) { $n, $v = $pair -split '=', 2; Set-Item "env:$n" $v; $names += $n }
$env:KYTY_BREADCRUMBS = '1'
try {
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_title" -Seconds 40 -Off -After $After -LimitSeconds 600
    ($out | Select-String -Pattern 'title:|record lines|fatal:|TIME LIMIT|emulator exited').Line
} finally {
    $env:KYTY_BREADCRUMBS = $null
    foreach ($n in $names) { Remove-Item "env:$n" -ErrorAction SilentlyContinue }
    Remove-Item C:\Dev\kyty_a2m_off -ErrorAction SilentlyContinue
}
$full = "$tools\bench_log_a2m_full.txt"
if (Test-Path $full) {
    Copy-Item $full "$tools\bench_log_${Name}_full.txt" -Force
    (Select-String -Path $full -Pattern '^\[a2m\] DB_ALPHA' | Select-Object -First 12).Line
    (Select-String -Path $full -Pattern '^\[a2m\] 2s' | Select-Object -Last 14).Line | Select-Object -Unique
    (Select-String -Path $full -Pattern 'ErrorDeviceLost|Fatal' | Select-Object -First 3).Line
}
$dir = "C:\Dev\KytyPS5\_diag_screens\skin\$Name"
New-Item -ItemType Directory -Path $dir -Force | Out-Null
Get-ChildItem C:\Dev\KytyPS5\_diag_screens -Filter 'a2m_*.png' | Move-Item -Destination $dir -Force
(Get-ChildItem $dir).Name -join ' '
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | ForEach-Object { "LEFTOVER $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
