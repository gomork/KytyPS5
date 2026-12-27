# 12-25: two gameplay boots back to back, the fix on in both: with the [heappartial]/[heapnull] diagnostics and without; per boot the fps of
# every 2 s block, the screenshots and the census. (Cross-boot fps is only a rough guide: compare the steady stretches.)
param([string]$Name = 'fixq')
$tools = 'C:\Dev\kyty_tools'
foreach ($state in @(@('diag', 'KYTY_DIAG_HEAP_PARTIAL=1'), @('plain', 'KYTY_DIAG_HEAP_PARTIAL=0'))) {
    $tag = "$Name$($state[0])"
    "== $(Get-Date -Format HH:mm) $tag"
    (& "$tools\run_fixp.ps1" -Name $tag -NoBuild -Env @($state[1])) | Select-Object -First 2
    $log = "$tools\bench_log_${tag}_full.txt"
    $fps = Select-String -Path $log -Pattern 'frame breakdown 2s: ([\d.]+) fps' | ForEach-Object { $_.Matches[0].Groups[1].Value }
    "fps per 2 s: $($fps -join ' ')"
    (Select-String -Path $log -Pattern '\[heapnull\] \d' | Select-Object -Last 1).Line
    "fatal/device lost: $((Select-String -Path $log -Pattern 'ErrorDeviceLost|Fatal').Count)"
}
& "$tools\gpuclock\gpuclock.exe" get
