# Three states inside one gameplay boot (as bench_exe.ps1 -After), 12 s each after a 4 s settle, order
# P F B B F P twice (a linear drift of the scene cancels):
#   plain = the default programs, fences as before        (kyty_rtbuf_pause present, kyty_chainpar_on absent)
#   batch = the default programs + chain side by side     (kyty_rtbuf_pause present, kyty_chainpar_on present;
#           parts 2, 4, 8 only: the programs that read flat DWORDs by address are requests, so paused too)
#   full  = by-address programs, no waits, side by side   (kyty_rtbuf_pause absent,  kyty_chainpar_on present)
# First 60 s for the by-address programs and bounds, then 45 s with the chainpar switch for the flat-by-address
# programs to be built. Marks: ab_marks_3.txt.
$tools = 'C:\Dev\kyty_tools'
$log   = 'C:\Dev\kyty_play.txt'
$out   = "$tools\ab_marks_3.txt"
$pause = 'C:\Dev\kyty_rtbuf_pause'
$chain = 'C:\Dev\kyty_chainpar_on'
function Set-File([string]$Path, [bool]$Present) {
    if ($Present) { New-Item -ItemType File -Path $Path -Force | Out-Null } else { Remove-Item $Path -ErrorAction SilentlyContinue }
}
function Run-State([string]$State) {
    Set-File $pause ($State -ne 'full')
    Set-File $chain ($State -ne 'plain')
    Start-Sleep 4
    Add-Content -Path $out -Value "$State $((Get-Item $log).Length)" -Encoding ascii
    Start-Sleep 12
    Add-Content -Path $out -Value "end $((Get-Item $log).Length)" -Encoding ascii
}
New-Item -ItemType File -Path C:\Dev\kyty_window_nowait_on -Force | Out-Null
Start-Sleep 60
Set-File $chain $true
Start-Sleep 45
Set-Content -Path $out -Value '' -Encoding ascii
foreach ($cycle in 1, 2) {
    foreach ($state in 'plain', 'full', 'batch', 'batch', 'full', 'plain') { Run-State $state }
}
Set-File $pause $false
Set-File $chain $false
Copy-Item $log "$tools\bench_log_ab3_full.txt" -Force
