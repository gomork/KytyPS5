# 12-24: does lazy readback change the picture (Logan's trousers)? Default build (lazy on). One gameplay boot:
# 25 s, then screenshots in the states  on / windows part off / all off / on / all off / windows part off / on,
# 10 s apart (files C:\Dev\kyty_lazyreadback_off, C:\Dev\kyty_lazywindows_off). Usage: as bench_exe.ps1 -After.
$tools = 'C:\Dev\kyty_tools'
function Shot([string]$name, [bool]$allOff, [bool]$windowsOff) {
    if ($allOff) { New-Item -ItemType File -Path C:\Dev\kyty_lazyreadback_off -Force | Out-Null } else { Remove-Item C:\Dev\kyty_lazyreadback_off -ErrorAction SilentlyContinue }
    if ($windowsOff) { New-Item -ItemType File -Path C:\Dev\kyty_lazywindows_off -Force | Out-Null } else { Remove-Item C:\Dev\kyty_lazywindows_off -ErrorAction SilentlyContinue }
    Start-Sleep 10
    & "$tools\kyty_input.ps1" -WaitMs 100 -Name "lazyshot_$name" | Out-Null
}
Start-Sleep 15
Shot '1_on' $false $false
Shot '2_v1only' $false $true
Shot '3_off' $true $false
Shot '4_on' $false $false
Shot '5_off' $true $false
Shot '6_v1only' $false $true
Shot '7_on' $false $false
Remove-Item C:\Dev\kyty_lazyreadback_off, C:\Dev\kyty_lazywindows_off -ErrorAction SilentlyContinue
Copy-Item C:\Dev\kyty_play.txt "$tools\bench_log_lazyshots_full.txt" -Force
