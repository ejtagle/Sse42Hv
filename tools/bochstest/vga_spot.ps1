# Take one stable spot snapshot from the live BX_VGA_RGB dump of a running rig.
#   -Tag wpe_vga1 -StartedAt "2026-11-30T23:17:23"
# Copies the dump to <outdir>\spot_<wall>s.bin + .png and prints wall/mtime/sha.
param(
  [string]$Tag = "wpe_vga1",
  [string]$StartedAt = "",
  [int]$W = 1280, [int]$H = 800, [int]$Bpp = 32
)
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b = Join-Path $root "bochstest"
$o = Join-Path $root "symbols\kd\vga\$Tag"
$rgb = Join-Path $b "vga_rgb_$Tag.bin"
$py = "C:\Users\ejtagle\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe"
$expect = $W * $H * ($Bpp / 8)
$f2 = $null
for ($i = 0; $i -lt 40; $i++) {
  $f = Get-Item $rgb -ErrorAction SilentlyContinue
  if ($null -ne $f -and $f.Length -eq $expect) {
    $m1 = $f.LastWriteTimeUtc.Ticks
    Start-Sleep -Milliseconds 250
    $f2 = Get-Item $rgb
    if ($f2.Length -eq $expect -and $f2.LastWriteTimeUtc.Ticks -eq $m1) { break }
  }
  Start-Sleep -Milliseconds 150
}
if ($null -eq $f2 -or $f2.Length -ne $expect) { throw "dump not stable/full: $rgb" }
$started = if ($StartedAt -ne "") { [datetime]$StartedAt } else { $f2.LastWriteTime }
$wall = [Math]::Round(((Get-Date) - $started).TotalSeconds, 1)
$name = "spot_{0}s" -f ([int]$wall)
Copy-Item $rgb (Join-Path $o "$name.bin") -Force
& $py (Join-Path $root "tools\raw2png.py") (Join-Path $o "$name.bin") (Join-Path $o "$name.png") $W $H $Bpp | Out-Null
$pngHash = (Get-FileHash (Join-Path $o "$name.png") -Algorithm SHA256).Hash
"spot $name wall_s=$wall dump_mtime=$($f2.LastWriteTime.ToString('HH:mm:ss.fff')) png_sha256=$pngHash"
