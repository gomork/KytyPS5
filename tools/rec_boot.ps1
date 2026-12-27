# Boots a binary with start-up switch files set (default: the recording thread, C:/Dev/kyty_recordthread_on), at
# the title or with -Game in gameplay, with a time limit: a boot that dies at start would leave bench_exe.ps1
# waiting for ever. The switch files are removed afterwards.
# rec_boot.ps1 -Exe <path> -Tag <tag> [-Game] [-Seconds n] [-After script] [-Off] [-Switches a,b] [-LimitSeconds n]
#   -Switches kyty_pipeline_on,kyty_recordthread_on   (file names in C:\Dev)      -Off = none
param([string]$Exe, [string]$Tag, [switch]$Game, [int]$Seconds = 40, [string]$After = '', [switch]$Off,
      [string[]]$Switches = @('kyty_recordthread_on'), [int]$LimitSeconds = 1200, [string[]]$Focus = @())
$all = @('kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on')
$all | ForEach-Object { Remove-Item "C:\Dev\$_" -ErrorAction SilentlyContinue }
if (-not $Off) { $Switches | ForEach-Object { New-Item -ItemType File -Path "C:\Dev\$_" -Force | Out-Null } }
try {
    $job = Start-Job -ScriptBlock {
        param($Exe, $Tag, $Game, $Seconds, $After, $Focus)
        $Focus = @("$Focus" -split ';' | Where-Object { $_ })   # (an array does not survive the job boundary)
        if ($Game) { & C:\Dev\kyty_tools\bench_exe.ps1 -Exe $Exe -Tag $Tag -Game -Seconds $Seconds -After $After -Focus $Focus }
        else { & C:\Dev\kyty_tools\bench_exe.ps1 -Exe $Exe -Tag $Tag -Seconds $Seconds -After $After -Focus $Focus }
    } -ArgumentList $Exe, $Tag, ([bool]$Game), $Seconds, $After, ($Focus -join ';')
    # A game that stops submitting while it loads is sampled and stopped at once (stall_watch.ps1).
    $watch = Start-Job -ScriptBlock { param($Tag, $Limit) & C:\Dev\kyty_tools\stall_watch.ps1 -Tag $Tag -MaxSeconds $Limit } -ArgumentList $Tag, $LimitSeconds
    if (Wait-Job $job -Timeout $LimitSeconds) {
        Receive-Job $job
    } else {
        "TIME LIMIT of $LimitSeconds s reached - stopping the boot"
        Copy-Item C:\Dev\kyty_play.txt "C:\Dev\kyty_tools\bench_log_${Tag}_timeout.txt" -Force -ErrorAction SilentlyContinue   # (what it was doing)
        Stop-Job $job
        Receive-Job $job
        Get-Process kyty_emulator -ErrorAction SilentlyContinue | Stop-Process -Force
    }
    Remove-Job $job -Force
    Stop-Job $watch -ErrorAction SilentlyContinue
    Receive-Job $watch
    Remove-Job $watch -Force
} finally {
    $all | ForEach-Object { Remove-Item "C:\Dev\$_" -ErrorAction SilentlyContinue }
}
$log = 'C:\Dev\kyty_play.txt'
"record lines: " + (@(Select-String -Path $log -Pattern '^\[record\]').Count) + "; pipeline lines: " + (@(Select-String -Path $log -Pattern '^\[pipeline\]').Count) + "; fatal: " + (@(Select-String -Path $log -Pattern 'Fatal Error|Error ---|DeviceLost').Count)
Select-String -Path $log -Pattern '^Error:|EXIT|not implemented' | Select-Object -First 5 | ForEach-Object { $_.Line }
Select-String -Path $log -Pattern '\[diag\] pipeline 2s' | Select-Object -Last 2 | ForEach-Object { $_.Line }
Select-String -Path $log -Pattern '\[diag\] resolve 2s' | Select-Object -Last 2 | ForEach-Object { $_.Line }
& C:\Dev\kyty_tools\gpuclock\gpuclock.exe get
