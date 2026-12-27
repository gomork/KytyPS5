# Contact sheet of a region of all PNGs in a folder matching a filter, with the file's index drawn on each tile.
param([string]$Dir, [string]$Filter = '*.png', [string]$Out, [int]$X = 0, [int]$Y = 31, [int]$W = 1296, [int]$H = 728, [double]$Scale = 0.5, [int]$Cols = 6, [int]$Skip = 0, [int]$Take = 100000)
Add-Type -AssemblyName System.Drawing
$files = @(Get-ChildItem $Dir -Filter $Filter | Sort-Object Name | Select-Object -Skip $Skip -First $Take)
if ($files.Count -eq 0) { 'no files'; exit 1 }
$tw = [int]($W * $Scale); $th = [int]($H * $Scale)
$rows = [Math]::Ceiling($files.Count / $Cols)
$sheet = New-Object System.Drawing.Bitmap ($tw * $Cols), ($th * $rows)
$g = [System.Drawing.Graphics]::FromImage($sheet)
$g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
$font = New-Object System.Drawing.Font 'Consolas', 13, ([System.Drawing.FontStyle]::Bold)
$i = 0
foreach ($f in $files) {
    $im  = [System.Drawing.Image]::FromFile($f.FullName)
    $dst = New-Object System.Drawing.Rectangle (($i % $Cols) * $tw), ([Math]::Floor($i / $Cols) * $th), $tw, $th
    $g.DrawImage($im, $dst, (New-Object System.Drawing.Rectangle $X, $Y, $W, $H), [System.Drawing.GraphicsUnit]::Pixel)
    $im.Dispose()
    $label = ($f.BaseName -replace '^sweep_', '') -replace '_\d{6}$', ''
    $g.FillRectangle([System.Drawing.Brushes]::Black, $dst.X, $dst.Y, 170, 20)
    $g.DrawString($label, $font, [System.Drawing.Brushes]::Yellow, $dst.X + 2, $dst.Y)
    $i++
}
$g.Dispose()
$sheet.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png); $sheet.Dispose()
"$Out ($i tiles, $tw x $th each)"
