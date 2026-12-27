# 12-26: compares binaries by alternating title boots (today's defaults, no switch files): for each round and each
# name boots exe\<name>.exe at the title and prints its summary line. Title scenes differ per boot: compare only
# boots of the same scene (same fps class / lookups) and the per-call numbers, not the fps across scenes.
#   run_exe_cmp.ps1 -Names base413,lto413 -Rounds 3 [-Seconds 40] [-Game]
param([string[]]$Names, [int]$Rounds = 3, [int]$Seconds = 40, [switch]$Game)
$tools = 'C:\Dev\kyty_tools'
for ($r = 1; $r -le $Rounds; $r++) {
    foreach ($n in $Names) {
        $tag = "cmp_${n}_r$r"
        if ($Game) { $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$n.exe" -Tag $tag -Game -Seconds $Seconds -Off -LimitSeconds 1500 }
        else { $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$n.exe" -Tag $tag -Seconds $Seconds -Off -LimitSeconds 600 }
        ($out | Select-String -Pattern "^$tag (title|game):|fatal: [1-9]|TIME LIMIT|could not install").Line
        $log = "$tools\bench_log_$tag.txt"
        if (Test-Path $log) {
            $line = (Select-String -Path $log -Pattern '\[exec2\] lanes 2s' | Select-Object -Last 1).Line
            if ($line) { '    ' + $line.Substring(0, [Math]::Min(230, $line.Length)) }
        }
    }
}
Get-Process kyty_emulator -ErrorAction SilentlyContinue | ForEach-Object { "STILL RUNNING: $($_.Id)" }
& "$tools\gpuclock\gpuclock.exe" get
