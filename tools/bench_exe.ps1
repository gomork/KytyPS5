# Benchmarks one emulator binary: installs it, boots to the title (and with -Game on into gameplay),
# lets the scene settle and measures for $Seconds: fps from the frame counter, and from the
# "[diag] frame breakdown" lines the GPU busy time and the GPU thread's CPU work per frame.
# Leaves the emulator stopped. One result line: "<tag> <where>: fps ..., cpu ms/frame ..., ..."
param([string]$Exe, [string]$Tag, [switch]$Game, [int]$Settle = 45, [int]$Seconds = 60, [string[]]$Focus = @(), [string]$After = '')
$tools   = 'C:\Dev\kyty_tools'
$install = 'C:\Dev\KytyPS5\_Build\windows\install'
$log     = 'C:\Dev\kyty_play.txt'
Get-Process kyty_emulator -ErrorAction SilentlyContinue | Stop-Process -Force
# The binary of the previous boot can stay mapped for a moment after its process is stopped: a failed copy would
# silently boot the old binary (happened 2026-12-23), so retry and stop if it does not go through.
$copied = $false
foreach ($try in 1..15) {
    Start-Sleep 2
    try { Copy-Item $Exe "$install\kyty_emulator.exe" -Force -ErrorAction Stop; $copied = $true; break } catch {}
}
if (-not $copied -or (Get-FileHash $Exe).Hash -ne (Get-FileHash "$install\kyty_emulator.exe").Hash) { "${Tag}: could not install $Exe"; exit 4 }
$env:KYTY_AUDIO_SPEED = '1'
& "$tools\gpuclock\gpuclock.exe" set 2850 | Out-Null
& "$tools\start_title.ps1" | Out-Null
if ($LASTEXITCODE -ne 0) { "${Tag}: no title"; exit 1 }
function Frame { [int][regex]::Match((Get-Process kyty_emulator | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1).MainWindowTitle, 'frame: (\d+)').Groups[1].Value }
if ($Game) {
    Start-Sleep 60
    & "$tools\kyty_input.ps1" -Keys J -HoldMs 3000 -WaitMs 30000 -Name "${Tag}_slots" | Out-Null
    & "$tools\kyty_input.ps1" -Keys J -HoldMs 3000 -WaitMs 30000 -Name "${Tag}_menu" | Out-Null
    & "$tools\kyty_input.ps1" -Keys J -HoldMs 3000 -WaitMs 5000 -Name "${Tag}_continue" | Out-Null
    # Gameplay: the frame counter passes 4800 and keeps moving.
    $deadline = (Get-Date).AddMinutes(25)
    while ((Get-Date) -lt $deadline) {
        Start-Sleep 10
        if (-not (Get-Process kyty_emulator -ErrorAction SilentlyContinue)) { "${Tag}: emulator exited"; exit 2 }
        if ((Frame) -gt 4800) { break }
    }
}
Start-Sleep $Settle
if (Select-String -Path $log -Pattern '--- (Fatal )?Error ---' -Quiet) { "${Tag}: emulator error"; Get-Process kyty_emulator -ErrorAction SilentlyContinue | Stop-Process -Force; exit 3 }
$lines0 = (Get-Content $log).Count
$f0 = Frame; $t0 = Get-Date
Start-Sleep $Seconds
$f1 = Frame; $t1 = Get-Date
& "$tools\kyty_input.ps1" -WaitMs 100 -Name "${Tag}_bench" | Out-Null
$new = Get-Content $log | Select-Object -Skip $lines0
$busy = @(); $work = @(); $wait = @(); $compiles = 0
# Per-call costs (independent of what the scene shows): materialization of draw stages and of
# plain compute programs, and the thread's CPU time per stage lookup or dispatch.
$drawCalls = 0; $drawMs = 0.0; $compCalls = 0; $compMs = 0.0; $lookups = 0
foreach ($l in $new) {
    $d = [regex]::Match($l, '(draw|compute) \(plain\) materialize 2s: (\d+) calls, total ([0-9.]+) ms')
    if ($d.Success) {
        $ms = [double]::Parse($d.Groups[3].Value, [Globalization.CultureInfo]::InvariantCulture)
        if ($d.Groups[1].Value -eq 'draw') { $drawCalls += [int]$d.Groups[2].Value; $drawMs += $ms } else { $compCalls += [int]$d.Groups[2].Value; $compMs += $ms }
    }
    $c = [regex]::Match($l, 'compute program lookups 2s: (\d+)')
    if ($c.Success) { $lookups += [int]$c.Groups[1].Value }
    $m = [regex]::Match($l, 'frame breakdown 2s: [0-9.]+ fps; GPU busy (\d+) ms/s.*GPU thread working (\d+) ms/s of which waiting on the GPU (\d+) ms/s')
    if ($m.Success) { $busy += [int]$m.Groups[1].Value; $work += [int]$m.Groups[2].Value; $wait += [int]$m.Groups[3].Value }
    if ($l -match 'driver=(\d+) ms' -and [int]$Matches[1] -ge 500) { $compiles++ }
}
$fps = ($f1 - $f0) / ($t1 - $t0).TotalSeconds
$avg = { param($a) if ($a.Count) { ($a | Measure-Object -Average).Average } else { 0 } }
$cpu = if ($fps -gt 0) { ((& $avg $work) - (& $avg $wait)) / $fps } else { 0 }
$gpu = if ($fps -gt 0) { (& $avg $busy) / $fps } else { 0 }
$where = if ($Game) { 'game' } else { 'title' }
$inv = [Globalization.CultureInfo]::InvariantCulture
$drawUs = if ($drawCalls) { 1000.0 * $drawMs / $drawCalls } else { 0 }
$compUs = if ($compCalls) { 1000.0 * $compMs / $compCalls } else { 0 }
$items  = $drawCalls + $lookups
$cpuMs  = ((& $avg $work) - (& $avg $wait)) * $work.Count * 2.0   # each breakdown line covers 2 s
$itemUs = if ($items) { 1000.0 * $cpuMs / $items } else { 0 }
[string]::Format($inv, "{0} {1}: fps {2:N2} (frames {3}..{4}), cpu {5:N1} ms/frame, gpu {6:N1} ms/frame, waiting {7:N0} ms/s, {8} slow compiles; per call: draw materialize {9:N2} us, compute materialize {10:N2} us, thread cpu {11:N1} us per lookup ({12} lookups)",
    $Tag, $where, $fps, $f0, $f1, $cpu, $gpu, (& $avg $wait), $compiles, $drawUs, $compUs, $itemUs, $items)
Copy-Item $log "C:\Dev\kyty_tools\bench_log_${Tag}.txt" -Force
# After the measurement: an optional script (same-session A/B toggles), then the profiles.
if ($After) { & $After }
# After the measurement: one 20 s sampling profile per focus function (callers and callees).
foreach ($f in $Focus) {
    $env:SAMPLER_FOCUS = $f
    & "$tools\profile_now.ps1" 2>&1 | Out-File -Encoding utf8 "C:\Dev\kyty_tools\profile_${Tag}_$($f -replace '[^A-Za-z0-9]', '_').txt"
    $env:SAMPLER_FOCUS = $null
}
Get-Process kyty_emulator -ErrorAction SilentlyContinue | Stop-Process -Force
