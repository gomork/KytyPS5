# 12-24: where does the execution thread's time go on the new DEFAULT (pipeline + chain dispatches side by side)?
# One gameplay boot of the installed build without switch files, 30 s measured, then one 25 s sampling profile per
# focus function (profile_<Name>_game_<focus>.txt) and the per-operation numbers.
param([string]$Name = 'dprof', [int]$Seconds = 30,
      [string[]]$Focus = @('GuestGpu::ExecutionThread', 'RenderExecutor::DispatchIndirectPass', 'RenderExecutor::DispatchDirectPass',
                           'PipelineCache::GetComputeProgram', 'RenderExecutor::ExecutePreparedDraw'))
$tools = 'C:\Dev\kyty_tools'
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
Get-ChildItem C:\Dev -File | Where-Object { $_.Name -match '^kyty_.*_(on|off)$|^kyty_rtbuf_pause$' } | Remove-Item -ErrorAction SilentlyContinue
$env:KYTY_BREADCRUMBS = '1'
try {
    $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${Name}_game" -Game -Seconds $Seconds -Off -Focus $Focus -LimitSeconds 1500
    ($out | Select-String -Pattern "game:|record lines|fatal:|TIME LIMIT|stall recorded|emulator exited").Line
} finally { $env:KYTY_BREADCRUMBS = $null }
$full = "$tools\bench_log_${Name}_game_full.txt"
Copy-Item C:\Dev\kyty_play.txt $full -Force
(Select-String -Path $full -Pattern 'ErrorDeviceLost|OUT OF ORDER' | Select-Object -First 4).Line | Where-Object { $_ } | ForEach-Object { $_.Substring(0, [Math]::Min(200, $_.Length)) }
python "$tools\perop_log.py" $full 12 | Select-Object -First 1
Get-ChildItem $tools -Filter "profile_${Name}_game_*" | ForEach-Object { "$($_.Name)  $($_.Length) bytes" }
& "$tools\gpuclock\gpuclock.exe" get
