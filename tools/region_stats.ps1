# Mean colour of a region in every PNG of a folder, and how far each is from the median of all: finds the
# screenshots of a sweep in which a region (Logan's arm) changed. Columns: distance, mean R G B, file.
param([string]$Dir, [string]$Filter = 'sweep_*.png', [int]$Left, [int]$Top, [int]$Width, [int]$Height, [int]$Show = 25)
Add-Type -AssemblyName System.Drawing
$rect = New-Object System.Drawing.Rectangle $Left, $Top, $Width, $Height
$rows = foreach ($f in (Get-ChildItem $Dir -Filter $Filter | Sort-Object Name)) {
    $bmp  = New-Object System.Drawing.Bitmap $f.FullName
    $data = $bmp.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::ReadOnly, [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
    $bytes = New-Object byte[] ($data.Stride * $Height)
    [System.Runtime.InteropServices.Marshal]::Copy($data.Scan0, $bytes, 0, $bytes.Length)
    $bmp.UnlockBits($data); $bmp.Dispose()
    $sr = 0.0; $sg = 0.0; $sb = 0.0
    for ($row = 0; $row -lt $Height; $row++) {
        $at = $row * $data.Stride
        for ($col = 0; $col -lt $Width; $col++) { $sb += $bytes[$at]; $sg += $bytes[$at + 1]; $sr += $bytes[$at + 2]; $at += 3 }
    }
    $n = $Width * $Height
    [pscustomobject]@{ Name = $f.BaseName; R = $sr / $n; G = $sg / $n; B = $sb / $n }
}
function Median($v) { $s = @($v | Sort-Object); $s[[int]($s.Count / 2)] }
$mr = Median $rows.R; $mg = Median $rows.G; $mb = Median $rows.B
"median R {0:N1} G {1:N1} B {2:N1} over {3} files" -f $mr, $mg, $mb, @($rows).Count
$rows | ForEach-Object { $_ | Add-Member -NotePropertyName D -NotePropertyValue ([Math]::Abs($_.R - $mr) + [Math]::Abs($_.G - $mg) + [Math]::Abs($_.B - $mb)) -PassThru } |
    Sort-Object D -Descending | Select-Object -First $Show | ForEach-Object { "{0,6:N1}  {1,5:N1} {2,5:N1} {3,5:N1}  {4}" -f $_.D, $_.R, $_.G, $_.B, $_.Name }
