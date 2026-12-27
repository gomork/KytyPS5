# 12-24: does a boot reach gameplay? Alternates boots of the installed build with the DEFAULT programs: one with
# chain dispatches side by side on from the start (pipeline switches + kyty_chainpar_on), one without. One line per
# boot: gameplay numbers, or the stall the watchdog recorded (stall_watch.ps1 -> stall_<tag>.txt).
param([int]$Rounds = 3, [string]$Name = 'soak', [int]$Seconds = 20)
$tools = 'C:\Dev\kyty_tools'
Remove-Item C:\Dev\kyty_rtbuf_on, C:\Dev\kyty_rtbufw_on, C:\Dev\kyty_window_nowait_on, C:\Dev\kyty_rtbuf_pause, C:\Dev\kyty_chainpar_on -ErrorAction SilentlyContinue
Copy-Item C:\Dev\KytyPS5\_Build\windows\install\kyty_emulator.exe "$tools\exe\$Name.exe" -Force
$env:KYTY_BREADCRUMBS = '1'
try {
    for ($i = 1; $i -le $Rounds; $i++) {
        foreach ($mode in 'on', 'off') {
            $sw = 'kyty_recordthread_on', 'kyty_pipeline_on', 'kyty_resolve_on'
            if ($mode -eq 'on') { $sw += 'kyty_chainpar_on' }
            $tag = "${Name}_${mode}$i"
            $out = & "$tools\rec_boot.ps1" -Exe "$tools\exe\$Name.exe" -Tag "${tag}_game" -Game -Seconds $Seconds -Switches $sw -LimitSeconds 1200
            Remove-Item C:\Dev\kyty_chainpar_on -ErrorAction SilentlyContinue
            $line = ($out | Select-String -Pattern "^${tag}_game game:|TIME LIMIT|stall recorded|emulator exited|fatal: [1-9]").Line -join ' | '
            Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_${tag}_game_full.txt" -Force
            "$(Get-Date -Format HH:mm) chainpar $mode #${i}: " + $line.Substring(0, [Math]::Min(230, $line.Length))
        }
    }
} finally {
    $env:KYTY_BREADCRUMBS = $null
    Remove-Item C:\Dev\kyty_chainpar_on -ErrorAction SilentlyContinue
}
& "$tools\gpuclock\gpuclock.exe" get
