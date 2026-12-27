# Gameplay: stable depth layout + storage barriers left out inside a pass, toggled TOGETHER (files
# kyty_depthlayout_on, kyty_storagepass_on): 3 timed off/on rounds, a screenshot in the last on state.
$files = 'C:\Dev\kyty_depthlayout_on', 'C:\Dev\kyty_storagepass_on'
$m = 'C:\Dev\kyty_tools\ab_marks_passes.txt'
$log = 'C:\Dev\kyty_play.txt'
$files | ForEach-Object { Remove-Item $_ -ErrorAction SilentlyContinue }
Set-Content -Path $m -Value '' -Encoding ascii
for ($r = 0; $r -lt 3; $r++) {
    Start-Sleep 4
    Add-Content -Path $m -Value "absent $((Get-Item $log).Length)" -Encoding ascii
    Start-Sleep 20
    Add-Content -Path $m -Value "end $((Get-Item $log).Length)" -Encoding ascii
    $files | ForEach-Object { New-Item -ItemType File -Path $_ -Force | Out-Null }
    Start-Sleep 4
    Add-Content -Path $m -Value "present $((Get-Item $log).Length)" -Encoding ascii
    Start-Sleep 20
    Add-Content -Path $m -Value "end $((Get-Item $log).Length)" -Encoding ascii
    if ($r -eq 2) { & C:\Dev\kyty_tools\kyty_input.ps1 -WaitMs 100 -Name "passes_game_on" | Out-Null }
    $files | ForEach-Object { Remove-Item $_ -ErrorAction SilentlyContinue }
}
Start-Sleep 3
Copy-Item $log C:\Dev\kyty_tools\bench_log_passes.txt -Force
