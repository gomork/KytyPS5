# 12-25: one gameplay boot, then the domain sampler (ab_after_domains.ps1): time of the execution thread(s) by guest
# queue and by shared part of the renderer. -Exec2: two execution threads (KYTY_EXEC2=1); -Free: free order from the start.
param([string]$Name = 'dom1', [switch]$Exec2, [switch]$Free)
$tools = 'C:\Dev\kyty_tools'
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | Remove-Item -ErrorAction SilentlyContinue
$env:KYTY_BREADCRUMBS = '1'
if ($Exec2) { $env:KYTY_EXEC2 = '1' }
if ($Free) { New-Item -ItemType File -Path C:\Dev\kyty_exec2free_on -Force | Out-Null }
try {
    Remove-Item "$tools\domains_now.txt", "$tools\bench_log_domains_full.txt" -ErrorAction SilentlyContinue
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 30 -Off -After "$tools\ab_after_domains.ps1" -LimitSeconds 1500
    ($out | Select-String -Pattern 'game:|record lines|fatal:|TIME LIMIT|stall recorded|emulator exited').Line
    $full = "$tools\bench_log_domains_full.txt"
    if (Test-Path $full) {
        Copy-Item $full "$tools\bench_log_${Name}_full.txt" -Force
        (Select-String -Path $full -Pattern 'ErrorDeviceLost|OUT OF ORDER|Fatal' | Select-Object -First 4).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(200, $_.Length)) }
        (Select-String -Path $full -Pattern 'frame breakdown 2s' | Select-Object -Last 4).Line
        (Select-String -Path $full -Pattern 'exec lane [01] 2s' | Select-Object -Last 2).Line
        Copy-Item "$tools\domains_now.txt" "$tools\domains_${Name}.txt" -Force
        Get-Content "$tools\domains_${Name}.txt"
    } else { 'NO LOG (the boot did not reach the measurement)' }
} finally {
    $env:KYTY_BREADCRUMBS = $null
    $env:KYTY_EXEC2 = $null
    Remove-Item C:\Dev\kyty_exec2free_on -ErrorAction SilentlyContinue
}
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | ForEach-Object { "LEFTOVER $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
