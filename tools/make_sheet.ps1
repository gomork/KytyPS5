# Contact sheet of the character region of the screenshots in a folder (4 x 2 tiles).
param([string]$Dir, [string]$Out, [int]$X = 230, [int]$Y = 230, [int]$W = 560, [int]$H = 529)
Add-Type -AssemblyName System.Drawing
$files = Get-ChildItem $Dir -Filter 'lazyshot_*.png' | Sort-Object Name
$sheet = New-Object System.Drawing.Bitmap ($W * 4), ($H * 2)
$g = [System.Drawing.Graphics]::FromImage($sheet)
$i = 0
foreach ($f in $files) {
    $im  = [System.Drawing.Image]::FromFile($f.FullName)
    $src = New-Object System.Drawing.Rectangle $X, $Y, $W, $H
    $dst = New-Object System.Drawing.Rectangle (($i % 4) * $W), ([Math]::Floor($i / 4) * $H), $W, $H
    $g.DrawImage($im, $dst, $src, [System.Drawing.GraphicsUnit]::Pixel)
    $im.Dispose()
    $i++
}
$g.Dispose()
$sheet.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png)
$sheet.Dispose()
"$Out ($i tiles)"
