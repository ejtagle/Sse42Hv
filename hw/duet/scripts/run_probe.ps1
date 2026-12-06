param(
  [Parameter(Mandatory = $true)][string]$Image,
  [Parameter(Mandatory = $true)][string]$Tag,
  [int]$Seconds = 240,
  [int]$CpuCount = 1,
  [int]$MemMB = 1024,
  [switch]$Frames,
  [string]$Geom = "1024x768x32,0xE0000000",
  [switch]$KeepCopy
)
$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$dir = Join-Path $root ("work\duet\probe\" + $Tag)
New-Item -ItemType Directory -Force $dir | Out-Null
$img = (Resolve-Path $Image).Path
$disk = Join-Path $dir "disk.img"
Write-Host ("copying {0} ({1:N0} B) -> {2}" -f $img, (Get-Item $img).Length, $disk)
Copy-Item $img $disk -Force
$cfg = Join-Path $dir "bc_$Tag.txt"
$log = Join-Path $dir "bochs_$Tag.log"
$com1 = Join-Path $dir "com1_$Tag.out"
$com2 = Join-Path $dir "com2_$Tag.out"
$vga = Join-Path $dir "vga_$Tag.txt"
$rgb = Join-Path $dir "vga_rgb_$Tag.bin"
$out = Join-Path $dir "stdout_$Tag.txt"
$err = Join-Path $dir "stderr_$Tag.txt"
$bios = Join-Path $root "edkenv\Bochs\bochs\bios\BIOS-bochs-latest"
$vgabios = Join-Path $root "edkenv\Bochs\bochs\bios\VGABIOS-lgpl\VGABIOS-lgpl-latest.bin"
$cfgText = @"
megs: $MemMB
romimage: file="$bios", address=0xfffe0000
vgaromimage: file="$vgabios"
cpu: count=$CpuCount, model=core2_penryn_t9600, ips=200000000
display_library: nogui
vga: extension=vbe
fw_cfg: enabled=0
port_e9_hack: enabled=1
ata0: enabled=1, ioaddr1=0x1f0, ioaddr2=0x3f0, irq=14
ata0-master: type=disk, mode=flat, path="$disk"
ata0-slave: type=none
ata1: enabled=1, ioaddr1=0x170, ioaddr2=0x370, irq=15
ata1-master: type=none
ata1-slave: type=none
boot: disk
com1: enabled=1, mode=file, dev="$com1"
com2: enabled=1, mode=file, dev="$com2"
log: "$log"
panic: action=report
error: action=report
clock: sync=none, time0=local
"@
Set-Content $cfg $cfgText -Encoding ASCII
Remove-Item $vga, $rgb, $out, $err, $log, $com1, $com2 -ErrorAction SilentlyContinue
$env:BX_VGA_DUMP = $vga
if ($Frames) { $env:BX_VGA_RGB = $rgb; $env:BX_VGA_GEOM = $Geom } else { Remove-Item Env:BX_VGA_RGB -ErrorAction SilentlyContinue; Remove-Item Env:BX_VGA_GEOM -ErrorAction SilentlyContinue }
$sw = [Diagnostics.Stopwatch]::StartNew()
$args = "/c `"`"$bochs`" -q -f `"$cfg`" > `"$out`" 2> `"$err`"`""
$p = Start-Process -FilePath "cmd.exe" -ArgumentList $args -PassThru -WindowStyle Hidden
Write-Host ("bochs pid={0} started {1}" -f $p.Id, (Get-Date).ToString("HH:mm:ss"))
$stopReason = "budget"
while ($sw.Elapsed.TotalSeconds -lt $Seconds) {
  if ($p.HasExited) { $stopReason = "process-exited"; break }
  Start-Sleep -Milliseconds 250
}
if (-not $p.HasExited) {
  & taskkill.exe /F /T /PID $p.Id 2>$null | Out-Null
  try { $p.WaitForExit(8000) | Out-Null } catch {}
}
$sw.Stop()
Start-Sleep -Milliseconds 500
function Read-Shared([string]$path) {
  if (-not (Test-Path $path)) { return "" }
  for ($i = 0; $i -lt 10; $i++) {
    try {
      $fs = [IO.File]::Open($path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
      $sr = New-Object IO.StreamReader($fs)
      $t = $sr.ReadToEnd(); $sr.Close(); $fs.Close(); return $t
    } catch { Start-Sleep -Milliseconds 200 }
  }
  return ""
}
$vgaText = Read-Shared $vga
$summary = [ordered]@{
  tag = $Tag; image = $img; image_sha256 = (Get-FileHash $img -Algorithm SHA256).Hash
  disk_sha256 = (Get-FileHash $disk -Algorithm SHA256).Hash
  wall_s = [Math]::Round($sw.Elapsed.TotalSeconds, 1); stop_reason = $stopReason
  bochs_exit = $(if ($p.HasExited) { $p.ExitCode } else { -999 })
  vga_text_bytes = $vgaText.Length
  vga_rgb_bytes = $(if (Test-Path $rgb) { (Get-Item $rgb).Length } else { 0 })
  com1_bytes = $(if (Test-Path $com1) { (Get-Item $com1).Length } else { 0 })
  com2_bytes = $(if (Test-Path $com2) { (Get-Item $com2).Length } else { 0 })
  dir = $dir
}
$summary | ConvertTo-Json | Set-Content (Join-Path $dir "RESULT.json") -Encoding ASCII
Write-Host ("done: wall={0}s stop={1} bochs_exit={2} vga={3}B rgb={4}B com1={5}B com2={6}B" -f $summary.wall_s, $summary.stop_reason, $summary.bochs_exit, $summary.vga_text_bytes, $summary.vga_rgb_bytes, $summary.com1_bytes, $summary.com2_bytes)
Write-Host "--- VGA TEXT ---"
$vgaText
Write-Host "--- END VGA TEXT ---"
