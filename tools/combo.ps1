# Holds $Hold (virtual key) while tapping $Tap, on the emulator window, then screenshots after $WaitMs.
param([int]$Hold = 0x5A, [int]$Tap = 0x49, [int]$HoldMs = 1500, [int]$WaitMs = 20000, [string]$Name = 'combo')
$old = 'C:\Dev\kyty_tools'
& "$old\kyty_input.ps1" -WaitMs 0 -Name "${Name}_before" | Out-Null # loads the KytyIn type, focuses the window
$h = (Get-Process kyty_emulator | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1).MainWindowHandle
[KytyIn]::SetForegroundWindow($h) | Out-Null
Start-Sleep -Milliseconds 300
$hs = [byte][KytyIn]::MapVirtualKey([uint32]$Hold, 0); $ts = [byte][KytyIn]::MapVirtualKey([uint32]$Tap, 0)
[KytyIn]::keybd_event([byte]$Hold, $hs, 0, [UIntPtr]::Zero)
Start-Sleep -Milliseconds 400
[KytyIn]::keybd_event([byte]$Tap, $ts, 0, [UIntPtr]::Zero)
Start-Sleep -Milliseconds $HoldMs
[KytyIn]::keybd_event([byte]$Tap, $ts, 2, [UIntPtr]::Zero)
Start-Sleep -Milliseconds 300
[KytyIn]::keybd_event([byte]$Hold, $hs, 2, [UIntPtr]::Zero)
& "$old\kyty_input.ps1" -WaitMs $WaitMs -Name "${Name}_after"
