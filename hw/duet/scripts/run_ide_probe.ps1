# IDE (ATA) variant of run_csm_probe.ps1.
#
# Why: the USB probe boots the same DUET image through Bochs's OHCI controller,
# which makes SeaBIOS take a constant stream of SMIs (measured: ~1M SMM entries
# in 120 s of a native boot too).  SMM itself is fine when the firmware runs
# natively, but this Bochs build's SMM+VMX restore path is incomplete
# ("SMM Restore: enable VMX host mode", then
#  "check_CR0(0x00010010): attempt to clear CR0.NE in vmx mode" -> PANIC), so an
# SMI taken while the hypervisor's guest is running kills the machine before the
# nested-PM code can be exercised end to end.
#
# Booting the SAME image from an ATA disk removes the USB-legacy SMI source while
# keeping the thing under test identical: bootmgfw -> CSM block I/O -> INT 13h ->
# SeaBIOS transition32/transition16 inside the VM86 thunk.
param(
  [Parameter(Mandatory = $true)][string]$Tag,
  [Parameter(Mandatory = $true)][string]$Disk,
  [int]$Seconds = 300,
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
$cfg  = Join-Path $dir "bc_$Tag.txt"
$log  = Join-Path $dir "bochs_$Tag.log"
$com1 = Join-Path $dir "com1_$Tag.out"
$com2 = Join-Path $dir "com2_$Tag.out"
$vga  = Join-Path $dir "vga_$Tag.txt"
$out  = Join-Path $dir "stdout_$Tag.txt"
$err  = Join-Path $dir "stderr_$Tag.txt"
$biosPath = Join-Path $root ("edkenv\Bochs\bochs\bios\SeaBIOS\" + $Bios)
$vgabios  = Join-Path $root "edkenv\Bochs\bochs\bios\VGABIOS-lgpl\VGABIOS-lgpl-latest.bin"
#
# Geometry: the image is 639,959,040 bytes.  255*63*512 = 8,225,280 B/cyl, so
# 640 cylinders x 16 heads x 63 spt = 330,301,440 B; use CHS 778 x 255 x 63
# = 6,401,832,960 B -- too big.  Bochs accepts a *larger* geometry than the file
# only if the file is at least that big, so instead declare the exact size with
# the smallest valid CHS: 63 spt, 16 heads -> 516,096 B/cyl; 1240 cylinders
# covers 639,959,040 B with 63,456 B spare.  Nothing past the file is read.
#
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
ata0-master: type=disk, mode=flat, path="$disk", cylinders=1240, heads=16, spt=63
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
Remove-Item $vga, $out, $err, $log, $com1, $com2 -ErrorAction SilentlyContinue
$env:BX_VGA_DUMP = $vga
Remove-Item Env:BX_VGA_RGB -ErrorAction SilentlyContinue
Remove-Item Env:BX_VGA_GEOM -ErrorAction SilentlyContinue
Remove-Item ($disk + ".lock") -Force -ErrorAction SilentlyContinue
$sw = [Diagnostics.Stopwatch]::StartNew()
$cmdArgs = "/c `"`"$bochs`" -q -f `"$cfg`" > `"$out`" 2> `"$err`"`""
$p = Start-Process -FilePath "cmd.exe" -ArgumentList $cmdArgs -PassThru -WindowStyle Hidden
Write-Host ("bochs pid={0} started {1}" -f $p.Id, (Get-Date).ToString("HH:mm:ss"))
$stopReason = "budget"
$bestVga = ""
$bestScore = -1
while ($sw.Elapsed.TotalSeconds -lt $Seconds) {
  if ($p.HasExited) { $stopReason = "process-exited"; break }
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
if ($bestScore -gt 0) { Set-Content (Join-Path $dir "vga_best_$Tag.txt") $bestVga -Encoding ASCII }
$c1 = Read-Shared $com1
$c2 = Read-Shared $com2
$summary = [ordered]@{
  tag = $Tag; disk = $disk; bios = $Bios; boot = "ata"
  boot_utc = (Get-Date).ToString("o")
  disk_sha256_after = (Get-FileHash $disk -Algorithm SHA256).Hash
  wall_s = [Math]::Round($sw.Elapsed.TotalSeconds, 1); stop_reason = $stopReason
  bochs_exit = $(if ($p.HasExited) { $p.ExitCode } else { -999 })
  vga_text_bytes = $vgaText.Length; com1_bytes = $c1.Length; com2_bytes = $c2.Length
  dir = $dir
}
$summary | ConvertTo-Json | Set-Content (Join-Path $dir "RESULT.json") -Encoding ASCII
Write-Host ("done: wall={0}s stop={1} bochs_exit={2} vga={3}B com1={4}B com2={5}B" -f $summary.wall_s, $summary.stop_reason, $summary.bochs_exit, $summary.vga_text_bytes, $summary.com1_bytes, $summary.com2_bytes)
