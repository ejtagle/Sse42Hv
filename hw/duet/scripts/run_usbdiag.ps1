param(
  [Parameter(Mandatory = $true)][string]$Tag,
  [Parameter(Mandatory = $true)][string]$Disk,
  [string]$UsbDisk = "",
  [string]$UsbHc = "ehci",          # ehci | uhci | none
  [int]$Seconds = 140,
  [int]$MemMB = 1024,
  [string]$Bios = "BIOS-bochs-latest",
  [string]$BochsExe = ""
)
$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
if ($BochsExe -ne "") { $bochs = (Resolve-Path $BochsExe).Path }
else { $bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe" }
$dir = Join-Path $root ("work\duet\probe\" + $Tag)
New-Item -ItemType Directory -Force $dir | Out-Null
$disk = (Resolve-Path $Disk).Path
$cfg = Join-Path $dir "bc_$Tag.txt"
$log = Join-Path $dir "bochs_$Tag.log"
$com1 = Join-Path $dir "com1_$Tag.out"
$com2 = Join-Path $dir "com2_$Tag.out"
$vga = Join-Path $dir "vga_$Tag.txt"
$out = Join-Path $dir "stdout_$Tag.txt"
$err = Join-Path $dir "stderr_$Tag.txt"
$biosPath = Join-Path $root ("edkenv\Bochs\bochs\bios\" + $Bios)
$vgabios = Join-Path $root "edkenv\Bochs\bochs\bios\VGABIOS-lgpl\VGABIOS-lgpl-latest.bin"
$usbLines = ""
if ($UsbDisk -ne "" -and $UsbHc -ne "none") {
  $u = (Resolve-Path $UsbDisk).Path
  if ($UsbHc -eq "ehci") {
    $usbLines = "usb_ehci: enabled=1`nusb_ehci: port1=disk, options1=`"speed:high, path:$u, proto:bbb`""
  } else {
    $usbLines = "usb_uhci: enabled=1`nusb_uhci: port2=disk, options2=`"path:$u, speed:full`""
  }
}
$cfgText = @"
megs: $MemMB
romimage: file="$biosPath", address=0xfffe0000
vgaromimage: file="$vgabios"
cpu: count=1, model=core2_penryn_t9600, ips=200000000
display_library: nogui
vga: extension=vbe
fw_cfg: enabled=0
port_e9_hack: enabled=1
ata0: enabled=1, ioaddr1=0x1f0, ioaddr2=0x3f0, irq=14
ata0-master: type=disk, mode=flat, path="$disk"
$usbLines
boot: disk
com1: enabled=1, mode=file, dev="$com1"
com2: enabled=1, mode=file, dev="$com2"
log: "$log"
panic: action=report
error: action=report
clock: sync=none, time0=local
"@
Set-Content $cfg $cfgText -Encoding ASCII
Remove-Item $vga, $out, $err, $log, $com1, $com2 -ErrorAction SilentlyContinue
$env:BX_VGA_DUMP = $vga
Remove-Item Env:BX_VGA_RGB -ErrorAction SilentlyContinue
Remove-Item Env:BX_VGA_GEOM -ErrorAction SilentlyContinue
$sw = [Diagnostics.Stopwatch]::StartNew()
Remove-Item ($disk + ".lock") -Force -ErrorAction SilentlyContinue
if ($UsbDisk -ne "") { Remove-Item ((Resolve-Path $UsbDisk).Path + ".lock") -Force -ErrorAction SilentlyContinue }
$args = "/c `"`"$bochs`" -q -f `"$cfg`" > `"$out`" 2> `"$err`"`""
$p = Start-Process -FilePath "cmd.exe" -ArgumentList $args -PassThru -WindowStyle Hidden
Write-Host ("bochs pid={0} started {1} at ({2})" -f $p.Id, (Get-Date).ToString("HH:mm:ss"), (Get-Date).ToString("o"))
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
Start-Sleep -Milliseconds 700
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
$c1 = Read-Shared $com1
$c2 = Read-Shared $com2
$summary = [ordered]@{
  tag = $Tag; disk = $disk; usb_disk = $UsbDisk; usb_hc = $UsbHc; bios = $Bios
  boot_utc = (Get-Date).ToString("o")
  disk_sha256_after = (Get-FileHash $disk -Algorithm SHA256).Hash
  wall_s = [Math]::Round($sw.Elapsed.TotalSeconds, 1); stop_reason = $stopReason
  bochs_exit = $(if ($p.HasExited) { $p.ExitCode } else { -999 })
  vga_text_bytes = $vgaText.Length; com1_bytes = $c1.Length; com2_bytes = $c2.Length
  dir = $dir
}
$summary | ConvertTo-Json | Set-Content (Join-Path $dir "RESULT.json") -Encoding ASCII
Write-Host ("done: wall={0}s stop={1} bochs_exit={2} vga={3}B com1={4}B com2={5}B" -f $summary.wall_s, $summary.stop_reason, $summary.bochs_exit, $summary.vga_text_bytes, $summary.com1_bytes, $summary.com2_bytes)
