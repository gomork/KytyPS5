# Sends keys to the emulator window, then screenshots it after $WaitMs.
# -Keys: letters/digits (each is its virtual key) or names Up/Down/Left/Right/Enter/Space, comma separated.
param([string]$Keys = '', [int]$HoldMs = 200, [int]$WaitMs = 1000, [string]$Name = 'shot')
if (-not ('KytyIn' -as [type])) {
    Add-Type -ReferencedAssemblies System.Drawing @'
using System;
using System.Runtime.InteropServices;
public static class KytyIn {
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int cmd);
    [DllImport("user32.dll")] public static extern uint MapVirtualKey(uint code, uint type);
    [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
}
'@
    [KytyIn]::SetProcessDPIAware() | Out-Null
}
Add-Type -AssemblyName System.Drawing
$p = Get-Process kyty_emulator -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
if (-not $p) { "no emulator window"; exit 1 }
$h = $p.MainWindowHandle
# 12-26: the keys go through the emulator's own scripted input (the file C:\Dev\kyty_keys.txt, taken by its window
# loop): no window focus is needed and nothing is typed into another window. An emulator that does not take the file
# within 3 s (an older build) gets synthetic key presses instead - only if its window really is in front.
$named = @{ Up = 0x26; Down = 0x28; Left = 0x25; Right = 0x27; Enter = 0x0D; Space = 0x20; Escape = 0x1B }
$sdl   = @{ Enter = 'Return' }
$list  = @($Keys -split ',' | Where-Object { $_ -ne '' })
if ($list.Count) {
    $file = 'C:\Dev\kyty_keys.txt'
    Remove-Item $file -ErrorAction SilentlyContinue
    $lines = $list | ForEach-Object { $n = if ($sdl.ContainsKey($_)) { $sdl[$_] } else { $_ }; "$n $HoldMs" }
    [System.IO.File]::WriteAllLines('C:\Dev\kyty_keys.tmp', [string[]]$lines)
    Move-Item 'C:\Dev\kyty_keys.tmp' $file -Force
    $taken = $false
    for ($i = 0; $i -lt 30 -and -not $taken; $i++) { Start-Sleep -Milliseconds 100; $taken = -not (Test-Path $file) }
    if ($taken) {
        Start-Sleep -Milliseconds ($list.Count * ($HoldMs + 150))
    } else {
        Remove-Item $file -ErrorAction SilentlyContinue
        $front = $false
        for ($try = 0; $try -lt 4 -and -not $front; $try++) {
            if ($try -gt 0) {
                [KytyIn]::keybd_event(0x12, 0, 0, [UIntPtr]::Zero)   # (a tap of Alt lifts the foreground lock)
                [KytyIn]::SetForegroundWindow($h) | Out-Null
                [KytyIn]::keybd_event(0x12, 0, 2, [UIntPtr]::Zero)
            } else {
                [KytyIn]::SetForegroundWindow($h) | Out-Null
            }
            Start-Sleep -Milliseconds 300
            $front = [KytyIn]::GetForegroundWindow() -eq $h
        }
        if (-not $front) {
            "KEYS NOT SENT: the emulator did not take the key file and its window could not be brought to the front"
            Add-Content C:\Dev\kyty_tools\kyty_input.log ("{0} {1}: keys {2} NOT SENT" -f (Get-Date -Format HH:mm:ss), $Name, $Keys)
        } else {
            foreach ($k in $list) {
                $vk = if ($named.ContainsKey($k)) { $named[$k] } else { [int][char]$k.ToUpper() }
                $scan = [byte][KytyIn]::MapVirtualKey([uint32]$vk, 0)
                [KytyIn]::keybd_event([byte]$vk, $scan, 0, [UIntPtr]::Zero)
                Start-Sleep -Milliseconds $HoldMs
                [KytyIn]::keybd_event([byte]$vk, $scan, 2, [UIntPtr]::Zero)
                Start-Sleep -Milliseconds 150
            }
        }
    }
}
Start-Sleep -Milliseconds $WaitMs
$r = New-Object KytyIn+RECT
[KytyIn]::GetWindowRect($h, [ref]$r) | Out-Null
$w = $r.Right - $r.Left; $ht = $r.Bottom - $r.Top
if ($w -gt 0 -and $ht -gt 0) {
    $bmp = New-Object System.Drawing.Bitmap $w, $ht
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    # The window's own content (PW_RENDERFULLCONTENT): also works while the display is off or the
    # window is covered, where a copy from the screen is black.
    $hdc = $g.GetHdc()
    $ok = [KytyIn]::PrintWindow($h, $hdc, 2)
    $g.ReleaseHdc($hdc)
    if (-not $ok) { $g.CopyFromScreen($r.Left, $r.Top, 0, 0, $bmp.Size) }
    $dir = 'C:\Dev\KytyPS5\_diag_screens'
    $file = Join-Path $dir ("{0}_{1}.png" -f $Name, (Get-Date -Format HHmmss))
    $bmp.Save($file, [System.Drawing.Imaging.ImageFormat]::Png)
    $g.Dispose(); $bmp.Dispose()
    $file
}
