# 12-24: build (unless -NoBuild), one title boot with KYTY_DIAG_SKIP_TARGET=1 and the per-function sweep
# (sweep_after.ps1); screenshots go to _diag_screens\skin\<Name>\.
param([string]$Name = 'sw1', [switch]$NoBuild, [string[]]$Env = @(), [string]$After = 'C:\Dev\kyty_tools\sweep_after.ps1', [double]$Scale = 0.34)
$tools = 'C:\Dev\kyty_tools'
if (-not $NoBuild) {
    & "$tools\build_main.ps1" *> $null
    if ($LASTEXITCODE -ne 0) { Select-String -Path "$tools\build_main.log" -Pattern 'error' | Select-Object -First 14 | ForEach-Object { $_.Line }; exit 1 }
}
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | Remove-Item -ErrorAction SilentlyContinue
Remove-Item C:\Dev\kyty_skiptarget.txt, C:\Dev\kyty_skipps.txt, C:\Dev\kyty_skipcs.txt, C:\Dev\kyty_skipdraw.txt -ErrorAction SilentlyContinue
$names = @('KYTY_DIAG_SKIP_TARGET', 'KYTY_DIAG_SKIP_PS'); $env:KYTY_DIAG_SKIP_TARGET = '1'; $env:KYTY_DIAG_SKIP_PS = '1'
foreach ($pair in $Env) { $n, $v = $pair -split '=', 2; Set-Item "env:$n" $v; $names += $n }
$env:KYTY_BREADCRUMBS = '1'
try {
    for ($try = 1; $try -le 14; $try++) {
        $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_title" -Seconds 25 -Off -After $After -LimitSeconds 2400
        ($out | Select-String -Pattern 'title:|fatal:|TIME LIMIT|emulator exited').Line
        if (-not (Test-Path "$tools\sweep_nologan.txt")) { break }
        "boot ${try}: a title scene without Logan ($(Get-Content "$tools\sweep_nologan.txt") material functions) - again"
    }
} finally {
    $env:KYTY_BREADCRUMBS = $null
    foreach ($n in $names) { Remove-Item "env:$n" -ErrorAction SilentlyContinue }
    Remove-Item C:\Dev\kyty_skiptarget.txt, C:\Dev\kyty_skipps.txt, C:\Dev\kyty_skipcs.txt, C:\Dev\kyty_skipdraw.txt -ErrorAction SilentlyContinue
}
$dir = "C:\Dev\KytyPS5\_diag_screens\skin\$Name"
New-Item -ItemType Directory -Path $dir -Force | Out-Null
Get-ChildItem C:\Dev\KytyPS5\_diag_screens -Filter 'sweep_*.png' | Move-Item -Destination $dir -Force
"$((Get-ChildItem $dir -Filter 'sweep_*.png').Count) screenshots; $(@(Get-Content "$tools\sweep_targets.txt").Count) functions"
if (Test-Path "$tools\bench_log_sweep_full.txt") {
    Copy-Item "$tools\bench_log_sweep_full.txt" "$tools\bench_log_${Name}_full.txt" -Force
    (Select-String -Path "$tools\bench_log_${Name}_full.txt" -Pattern 'ErrorDeviceLost|Fatal|passes not run|draws dropped|dispatches dropped' | Select-Object -Last 4).Line
}
& "$tools\make_sheet2.ps1" -Dir $dir -Filter 'sweep_*.png' -Out "$dir\sheet_$Name.png" -Scale $Scale -Cols 6
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | ForEach-Object { "LEFTOVER $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
