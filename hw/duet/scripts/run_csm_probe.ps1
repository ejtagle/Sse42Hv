param(
  [Parameter(Mandatory = $true)][string]$Tag,
  [Parameter(Mandatory = $true)][string]$Disk,
  [ValidateSet("ohci","uhci","ehci","none")][string]$UsbHc = "ohci",
  [string]$UsbDisk = "",
  [string]$UsbPort = "port1",
  [int]$Seconds = 200,
  [int]$MemMB = 1024,
  [int]$CpuCount = 1,
  [string]$Bios = "bios.bin-1.16.0",
  [string]$BiosAddr = '0xfffc0000',
  [string]$VgaExt = 'vbe',
  [string]$BochsExe = ""
)
$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
if ($BochsExe -ne "") { $bochs = (Resolve-Path $BochsExe).Path }
else { $bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe" }
$dir = Join-Path $root ("work\duet\probe_csm\" + $Tag)
New-Item -ItemType Directory -Force $dir | Out-Null
$disk = (Resolve-Path $Disk).Path
$cfg = Join-Path $dir "bc_$Tag.txt"
$log = Join-Path $dir "bochs_$Tag.log"
$com1 = Join-Path $dir "com1_$Tag.out"
$com2 = Join-Path $dir "com2_$Tag.out"
$vga = Join-Path $dir "vga_$Tag.txt"
$out = Join-Path $dir "stdout_$Tag.txt"
$err = Join-Path $dir "stderr_$Tag.txt"
$biosPath = Join-Path $root ("edkenv\Bochs\bochs\bios\SeaBIOS\" + $Bios)
$vgabios = Join-Path $root "edkenv\Bochs\bochs\bios\VGABIOS-lgpl\VGABIOS-lgpl-latest.bin"
$usbLines = ""
if ($UsbDisk -ne "" -and $UsbHc -ne "none") {
  $u = (Resolve-Path $UsbDisk).Path
  $portNum = $UsbPort -replace '^port',''
  if ($UsbHc -eq "ehci") {
    $usbLines = "usb_ehci: enabled=1`nusb_ehci: $UsbPort=disk, options$portNum=`"path:$u, proto:bbb, speed:high`""
  } elseif ($UsbHc -eq "ohci") {
    $usbLines = "usb_ohci: enabled=1`nusb_ohci: $UsbPort=disk, options$portNum=`"path:$u, proto:bbb`""
  } else {
    $usbLines = "usb_uhci: enabled=1`nusb_uhci: $UsbPort=disk, options$portNum=`"path:$u, proto:bbb, speed:full`""
  }
}
$cfgText = @"
megs: $MemMB
romimage: file="$biosPath", address=$BiosAddr
vgaromimage: file="$vgabios"
cpu: count=$CpuCount, model=core2_penryn_t9600, ips=200000000
display_library: nogui
vga: extension=$VgaExt
fw_cfg: enabled=0
port_e9_hack: enabled=1
ata0: enabled=1, ioaddr1=0x1f0, ioaddr2=0x3f0, irq=14
ata0-master: type=none
ata0-slave: type=none
ata1: enabled=1, ioaddr1=0x170, ioaddr2=0x370, irq=15
ata1-master: type=none
ata1-slave: type=none
$usbLines
boot: cdrom, disk, floppy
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
Remove-Item ($disk + ".lock") -Force -ErrorAction SilentlyContinue
if ($UsbDisk -ne "") { Remove-Item ((Resolve-Path $UsbDisk).Path + ".lock") -Force -ErrorAction SilentlyContinue }
$sw = [Diagnostics.Stopwatch]::StartNew()
$args = "/c `"`"$bochs`" -q -f `"$cfg`" > `"$out`" 2> `"$err`"`""
$p = Start-Process -FilePath "cmd.exe" -ArgumentList $args -PassThru -WindowStyle Hidden
Write-Host ("bochs pid={0} started {1}" -f $p.Id, (Get-Date).ToString("HH:mm:ss"))
$stopReason = "budget"
$bestVga = ""
$bestScore = -1
while ($sw.Elapsed.TotalSeconds -lt $Seconds) {
  if ($p.HasExited) { $stopReason = "process-exited"; break }
  #
  # The 0xB8000 dump is rewritten only when the text buffer changes; sample it
  # so a later graphics mode switch (Windows Boot Manager) cannot erase the
  # firmware banner we want to photograph.
  #
  if (Test-Path $vga) {
    try {
      $snap = [IO.File]::ReadAllText($vga)
      $score = ($snap.ToCharArray() | Where-Object { $_ -ne ' ' -and $_ -ne "`n" -and $_ -ne "`r" }).Count
      if ($score -gt $bestScore) { $bestScore = $score; $bestVga = $snap }
    } catch { }
  }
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
if ($bestScore -gt 0) {
  Set-Content (Join-Path $dir "vga_best_$Tag.txt") $bestVga -Encoding ASCII
  Write-Host ("vga_best snapshot: {0} non-blank chars" -f $bestScore)
}
$c1 = Read-Shared $com1
$c2 = Read-Shared $com2
$summary = [ordered]@{
  tag = $Tag; disk = $disk; usb_disk = $UsbDisk; usb_hc = $UsbHc; usb_port = $UsbPort; bios = $Bios
  boot_utc = (Get-Date).ToString("o")
  disk_sha256_after = (Get-FileHash $disk -Algorithm SHA256).Hash
  wall_s = [Math]::Round($sw.Elapsed.TotalSeconds, 1); stop_reason = $stopReason
  bochs_exit = $(if ($p.HasExited) { $p.ExitCode } else { -999 })
  vga_text_bytes = $vgaText.Length; com1_bytes = $c1.Length; com2_bytes = $c2.Length
  dir = $dir
}
$summary | ConvertTo-Json | Set-Content (Join-Path $dir "RESULT.json") -Encoding ASCII
Write-Host ("done: wall={0}s stop={1} bochs_exit={2} vga={3}B com1={4}B com2={5}B" -f $summary.wall_s, $summary.stop_reason, $summary.bochs_exit, $summary.vga_text_bytes, $summary.com1_bytes, $summary.com2_bytes)
Write-Host "--- VGA TEXT ---"
$vgaText
Write-Host "--- END VGA TEXT ---"

