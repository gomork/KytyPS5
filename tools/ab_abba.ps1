# Same-session A/B of a run-time switch file in the order A B B A (a linear drift of the scene cancels):
# A = file absent, B = file present, each $Seconds long after a 4 s settle. Marks as ab_toggle.ps1 writes them.
param([string]$File, [int]$Seconds = 12, [string]$Out = 'C:\Dev\kyty_tools\ab_marks_abba.txt', [int]$Cycles = 1)
$log = 'C:\Dev\kyty_play.txt'
Set-Content -Path $Out -Value '' -Encoding ascii
function Run-State([bool]$Present) {
    if ($Present) { New-Item -ItemType File -Path $File -Force | Out-Null } else { Remove-Item $File -ErrorAction SilentlyContinue }
    Start-Sleep 4   # the switch is polled every 2 s
    Add-Content -Path $Out -Value "$(if ($Present) { 'present' } else { 'absent' }) $((Get-Item $log).Length)" -Encoding ascii
    Start-Sleep $Seconds
    Add-Content -Path $Out -Value "end $((Get-Item $log).Length)" -Encoding ascii
}
for ($c = 0; $c -lt $Cycles; $c++) {
    Run-State $false; Run-State $true; Run-State $true; Run-State $false
}
Remove-Item $File -ErrorAction SilentlyContinue
