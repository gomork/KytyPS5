# Gameplay boots of several binaries with all three pipeline switches on; prints each boot's summary line and
# its scene variant (rows used / distinct targets of the call table, last value in the log).
param([string[]]$Names = @('pipe_s2c', 'pgo2', 'lto2'), [int]$Seconds = 45, [string]$Suffix = '')
foreach ($n in $Names) {
    $tag = "pb_$n$Suffix"
    $out = & C:\Dev\kyty_tools\rec_boot.ps1 -Exe "C:\Dev\kyty_tools\exe\$n.exe" -Tag $tag -Game -Seconds $Seconds -Switches kyty_recordthread_on,kyty_pipeline_on,kyty_resolve_on -LimitSeconds 1500
    ($out | Select-String -Pattern "^$tag game:|fatal:|TIME LIMIT").Line
    $log = "C:\Dev\kyty_tools\bench_log_$tag.txt"
    if (Test-Path $log) {
        (Select-String -Path $log -Pattern 'call table at .*: \d+ rows .*, (\d+) used, (\d+) distinct' | Select-Object -Last 1).Line
        (Select-String -Path $log -Pattern 'compute \(plain\) materialize 2s' | Select-Object -Last 1).Line.Substring(0, 150)
    }
}
& C:\Dev\kyty_tools\gpuclock\gpuclock.exe get
