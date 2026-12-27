# Same-session A/B of a run-time switch file: toggles it every $Seconds for $Rounds rounds (off first: file absent)
# and writes the emulator log's byte length at each change to $Out, so diag lines can be split by state.
param([string]$File = 'C:\Dev\kyty_cpusummary_off', [int]$Rounds = 2, [int]$Seconds = 30, [string]$Out = 'C:\Dev\kyty_tools\ab_marks.txt')
$log = 'C:\Dev\kyty_play.txt'
Remove-Item $File -ErrorAction SilentlyContinue
Set-Content -Path $Out -Value '' -Encoding ascii
for ($r = 0; $r -lt $Rounds; $r++) {
    Start-Sleep 4   # the switch is polled every 2 s
    Add-Content -Path $Out -Value "absent $((Get-Item $log).Length)" -Encoding ascii
    Start-Sleep $Seconds
    Add-Content -Path $Out -Value "end $((Get-Item $log).Length)" -Encoding ascii
    New-Item -ItemType File -Path $File -Force | Out-Null
    Start-Sleep 4
    Add-Content -Path $Out -Value "present $((Get-Item $log).Length)" -Encoding ascii
    Start-Sleep $Seconds
    Add-Content -Path $Out -Value "end $((Get-Item $log).Length)" -Encoding ascii
    Remove-Item $File -ErrorAction SilentlyContinue
}
