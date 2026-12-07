# One graphics capture with the HOLD build: the menu paints the one-screen page
# and stops in a dead loop, so the test-only RAM copy at 0x20000000 is stable and
# BX_MEMDUMP can read it at any later moment.
#
#   powershell -ExecutionPolicy Bypass -File tools\capture_hold.ps1 -Menu <efi> -Width 1024 -Height 768 -Tag <name>
param(
    [Parameter(Mandatory = $true)][string]$Menu,
    [int]$Width = 1024,
    [int]$Height = 768,
    [Parameter(Mandatory = $true)][string]$Tag,
    [int]$DumpTicks = 9000
)
$ErrorActionPreference = "Stop"
$repo = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
Set-Location $repo
$out = Join-Path $repo "out\capture3"
New-Item -ItemType Directory -Force -Path $out | Out-Null

$bochs = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\edkenv\Bochs\bochs\obj-release\bochs.exe"
$bios = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\edkenv\Bochs\bochs\bios\BIOS-bochs-latest"
$vgarom = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\edkenv\Bochs\bochs\bios\VGABIOS-lgpl-latest.bin"

$img = Join-Path $out "img_$Tag.img"
python hw\release\mk_bootusb.py --out $img --driver "out\banner-baseline\Sse42HvDxe_prod.efi" --bootmenu $Menu --no-blob-check |
    Select-Object -Last 1

$com1 = Join-Path $out "com1_$Tag.out"
$frame = Join-Path $out "frame_$Tag.bin"
$log = Join-Path $out "bochs_$Tag.log"
$vga = Join-Path $out "vga_$Tag.txt"
$cfg = Join-Path $out "bochsrc_$Tag.txt"
foreach ($f in @($com1, $frame, $log)) { Remove-Item $f -Force -ErrorAction SilentlyContinue }

@"
megs: 1024
romimage: file="$bios", address=0xfffe0000
vgaromimage: file="$vgarom"
cpu: count=2, model=core2_penryn_t9600, ips=400000000
display_library: nogui
pci: enabled=0
vga: extension=vbe
fw_cfg: enabled=0
port_e9_hack: enabled=1
ata0: enabled=1, ioaddr1=0x1f0, ioaddr2=0x3f0, irq=14
ata0-master: type=disk, mode=flat, path="$img"
boot: disk
com1: enabled=1, mode=file, dev="$com1"
log: "$log"
panic: action=report
error: action=report
clock: sync=none, time0=local
"@ | Set-Content $cfg -Encoding ascii

$env:BX_MEMDUMP = ("0x20000000,{0},{1},{2}" -f ($Width * $Height * 4), $frame, $DumpTicks)
$env:BX_VGA_DUMP = $vga
$env:BX_KEYINJECT = (Join-Path $out "keys_$Tag.txt")
Write-Output "=== ${Tag}: bochs, dump at $DumpTicks ticks (20 ms each) ==="
$proc = Start-Process -FilePath $bochs -ArgumentList @("-q", "-f", $cfg) -PassThru -NoNewWindow
$limit = [Math]::Ceiling($DumpTicks * 0.02) + 45
$deadline = (Get-Date).AddSeconds($limit)
while ((Get-Date) -lt $deadline) {
    Start-Sleep -Milliseconds 1000
    if ((Test-Path $frame) -and ((Get-Item $frame).Length -eq ($Width * $Height * 4))) { break }
    if ($proc.HasExited) { break }
}
Start-Sleep -Seconds 1
if (-not $proc.HasExited) { $proc.Kill(); $proc.WaitForExit(5000) | Out-Null }
Remove-Item Env:\BX_MEMDUMP, Env:\BX_VGA_DUMP -ErrorAction SilentlyContinue

if (-not (Test-Path $frame)) { Write-Output "CAPTURE $Tag FAILED: no frame"; exit 1 }
$png = Join-Path $repo ("docs\screenshots\{0}.png" -f $Tag)
python tools\raw2png.py $frame $png $Width $Height 32 | Select-Object -Last 1
Write-Output ("png: {0} ({1} bytes)" -f $png, (Get-Item $png).Length)
Select-String -Path $com1 -Pattern "SSE42HV-BOOTMENU" | Select-Object -Last 10 | ForEach-Object { "  " + $_.Line.Trim() }
