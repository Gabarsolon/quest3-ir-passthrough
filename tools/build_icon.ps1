<#
.SYNOPSIS
  Regenerates the Quest IR launcher icons from the monochrome VR headset art.
.DESCRIPTION
  Source art (white neon lines on black) is used two ways:
    * legacy mipmaps per density (full bleed, black background kept)
    * adaptive-icon foreground (432 px, art scaled into the 66% safe zone with
      an alpha mask derived from luminance so the background layer shows through)
  minSdk is 26, so mipmap-anydpi-v26 drives the launcher; the density PNGs are
  fallbacks for launchers that ignore adaptive icons.
.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File .\tools\build_icon.ps1
#>
param(
    [string]$In = (Join-Path $PSScriptRoot '..\headset\app\icon-source\quest-ir-logo.png')
)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

$res = Join-Path $PSScriptRoot '..\headset\app\res'
if (-not (Test-Path $In)) { throw "Source art not found: $In" }
Write-Host "source: $In"

$src = New-Object System.Drawing.Bitmap $In
try {
    $sourceAr = $src.Width / $src.Height
    if ([Math]::Abs($sourceAr - 1) -gt 0.01) { Write-Warning "Source is not square ($($src.Width)x($src.Height)); icons will be padded." }

    function New-Resized([System.Drawing.Bitmap]$bmp, [int]$w, [int]$h) {
        $out = New-Object System.Drawing.Bitmap $w, $h
        $g = [System.Drawing.Graphics]::FromImage($out)
        try {
            $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
            $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
            $g.DrawImage($bmp, 0, 0, $w, $h)
        } finally { $g.Dispose() }
        return $out
    }

    foreach ($entry in @(@('mipmap-mdpi', 48), @('mipmap-hdpi', 72), @('mipmap-xhdpi', 96),
                         @('mipmap-xxhdpi', 144), @('mipmap-xxxhdpi', 192))) {
        $dir = Join-Path $res $entry[0]
        New-Item -ItemType Directory -Force $dir | Out-Null
        $bmp = New-Resized $src $entry[1] $entry[1]
        try { $bmp.Save((Join-Path $dir 'ic_launcher.png'), [System.Drawing.Imaging.ImageFormat]::Png) }
        finally { $bmp.Dispose() }
        Write-Host ("legacy {0,-18} {1}x{1}" -f $entry[0], $entry[1])
    }

    # Adaptive foreground: 432 px layer, art at 66% (305 px) inside the safe zone.
    $layer = 432
    $artPx = [int]($layer * 0.66)
    $offset = [int](($layer - $artPx) / 2)
    $art = New-Resized $src $artPx $artPx
    try {
        $fg = New-Object System.Drawing.Bitmap $layer, $layer
        try {
            for ($y = 0; $y -lt $artPx; $y++) {
                for ($x = 0; $x -lt $artPx; $x++) {
                    $p = $art.GetPixel($x, $y)
                    # Art is light-on-dark: use luminance as alpha, keep the colour.
                    $lum = [int](0.2126 * $p.R + 0.7152 * $p.G + 0.0722 * $p.B)
                    if ($lum -gt 0) {
                        $fg.SetPixel($x + $offset, $y + $offset, [System.Drawing.Color]::FromArgb($lum, $p.R, $p.G, $p.B))
                    }
                }
            }
            $foreground = Join-Path $res 'mipmap-anydpi\ic_launcher_foreground.png'
            $fg.Save($foreground, [System.Drawing.Imaging.ImageFormat]::Png)
            Write-Host "adaptive foreground    432x432 ($artPx px art)"
        } finally { $fg.Dispose() }
    } finally { $art.Dispose() }
} finally { $src.Dispose() }

Write-Host 'icons regenerated'