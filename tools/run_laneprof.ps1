# 12-26: one gameplay boot with two execution lanes + two command streams, then one 20 s sampling profile per lane
# (focus = the lane's operation wrapper): what each lane's operations spend their time in, with callers and callees.
#   run_laneprof.ps1 -Name lp1 [-Env A=1,B=2] [-Also file,...] [-Focus f1,f2] [-Lines n]
param([string]$Name = 'lp1', [string[]]$Env = @('KYTY_EXEC2=1', 'KYTY_EXEC2_STREAMS=2', 'KYTY_PIPE_DEPTH=8192'),
      [string[]]$Also = @('C:\Dev\kyty_exec2free_on', 'C:\Dev\kyty_threadsplit_overlap'),
      [string[]]$Focus = @('ExecuteComputeQueueOperation', 'ExecuteGraphicsQueueOperation'), [int]$Lines = 70)
$tools = 'C:\Dev\kyty_tools'
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | Remove-Item -ErrorAction SilentlyContinue
foreach ($f in $Also) { New-Item -ItemType File -Path $f -Force | Out-Null }
$names = @('KYTY_BREADCRUMBS')
$env:KYTY_BREADCRUMBS = '1'
foreach ($pair in $Env) { $n, $v = $pair -split '=', 2; Set-Item "env:$n" $v; $names += $n }
try {
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds 30 -Off -Focus $Focus -LimitSeconds 1500
    ($out | Select-String -Pattern 'game:|record lines|fatal:|TIME LIMIT|stall recorded|emulator exited').Line
    $log = 'C:\Dev\kyty_play.txt'
    Copy-Item $log "$tools\bench_log_${Name}_full.txt" -Force -ErrorAction SilentlyContinue
    (Select-String -Path $log -Pattern 'ErrorDeviceLost|OUT OF ORDER|Fatal' | Select-Object -First 4).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(200, $_.Length)) }
    (Select-String -Path $log -Pattern 'frame breakdown 2s' | Select-Object -Last 3).Line
    (Select-String -Path $log -Pattern 'exec lane [01] 2s' | Select-Object -Last 2).Line | ForEach-Object { $_.Substring(0, [Math]::Min(420, $_.Length)) }
    foreach ($f in $Focus) {
        $file = "$tools\profile_${Name}_game_$($f -replace '[^A-Za-z0-9]', '_').txt"
        "=== $f ($file)"
        if (Test-Path $file) { python "$tools\prof_focus.py" $file $f $Lines } else { 'no profile' }
    }
} finally {
    foreach ($n in $names) { Remove-Item "env:$n" -ErrorAction SilentlyContinue }
    foreach ($f in $Also) { Remove-Item $f -ErrorAction SilentlyContinue }
}
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off|pause)$' } | ForEach-Object { "LEFTOVER $($_.Name)" }
& "$tools\gpuclock\gpuclock.exe" get
