# Capture the boot manager's one-screen graphics menu from a test-only build.
#
#   powershell -ExecutionPolicy Bypass -File tools/capture_gfx_menu.ps1 `
#       -Menu out/gfxmenu-shot/Sse42HvBootMenu.efi -Driver out/final-release/Sse42HvDxe_prod.efi `
#       -Width 1024 -Height 768 -Tag gfxmenu-1024x768
#
# The pre-PCI Bochs VBE linear framebuffer cannot be read back by BX_VGA_RGB
# (measured: 0xFF everywhere), so the menu is built with
# -DSSE42HV_BOOTMENU_SCREENSHOT=1: it copies the finished framebuffer to RAM at
# 0x20000000, which BX_MEMDUMP reads.  The shipped image does not contain the
# copy.  This script writes the raw dump, converts it with tools/raw2png.py and
# keeps the COM1 marker stream as the machine-readable proof of the mode.

param(
    [Parameter(Mandatory = $true)][string]$Menu,
    [Parameter(Mandatory = $true)][string]$Driver,
    [int]$Width = 1024,
    [int]$Height = 768,
    [string]$Tag = "gfxmenu",
    [string]$OutDir = "out/capture",
    [string]$Bochs = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\edkenv\Bochs\bochs\obj-release\bochs.exe",
    [string]$Bios = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\edkenv\Bochs\bochs\bios\BIOS-bochs-latest",
    [string]$VgaRom = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\edkenv\Bochs\bochs\bios\VGABIOS-lgpl-latest.bin",
    [int]$Seconds = 300,
    [int]$DumpDelay = 6000
)

$ErrorActionPreference = "Stop"
$repo = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
Set-Location $repo
$OutDir = Join-Path $repo $OutDir
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$python = "python"
$image = Join-Path $OutDir "menu-$Tag.img"
Write-Output "=== building the test image ($Tag) ==="
& $python hw\release\mk_bootusb.py --out $image --driver $Driver --bootmenu $Menu --no-blob-check 2>&1 |
    Select-Object -Last 3

$com1 = Join-Path $OutDir "com1-$Tag.out"
$frame = Join-Path $OutDir "frame-$Tag.bin"
$vga = Join-Path $OutDir "vga-$Tag.txt"
$log = Join-Path $OutDir "bochs-$Tag.log"
$cfg = Join-Path $OutDir "bochsrc-$Tag.txt"
foreach ($f in @($com1, $frame, $vga, $log)) { Remove-Item $f -Force -ErrorAction SilentlyContinue }

@"
megs: 1024
romimage: file="$Bios", address=0xfffe0000
vgaromimage: file="$VgaRom"
cpu: count=2, model=core2_penryn_t9600, ips=200000000
display_library: nogui
pci: enabled=0
vga: extension=vbe
fw_cfg: enabled=0
port_e9_hack: enabled=1
ata0: enabled=1, ioaddr1=0x1f0, ioaddr2=0x3f0, irq=14
ata0-master: type=disk, mode=flat, path="$image"
ata0-slave: type=none
ata1: enabled=1, ioaddr1=0x170, ioaddr2=0x370, irq=15
ata1-master: type=none
ata1-slave: type=none
boot: disk
com1: enabled=1, mode=file, dev="$com1"
log: "$log"
panic: action=report
error: action=report
clock: sync=none, time0=local
"@ | Set-Content $cfg -Encoding ascii

$env:BX_MEMDUMP = ("0x20000000,{0},{1},{2}" -f ($Width * $Height * 4), $frame, $DumpDelay)
$env:BX_VGA_DUMP = $vga
$env:BX_KEYINJECT = (Join-Path $OutDir "keys-$Tag.txt")

Write-Output "=== running bochs ($Tag) ==="
$proc = Start-Process -FilePath $Bochs -ArgumentList @("-q", "-f", $cfg) -PassThru -NoNewWindow
$deadline = (Get-Date).AddSeconds($Seconds)
$markerSeen = $false
while ((Get-Date) -lt $deadline) {
    Start-Sleep -Milliseconds 500
    if ((Test-Path $com1) -and ((Get-Content $com1 -Raw -ErrorAction SilentlyContinue) -match "gfx menu begin|menu begin")) {
        $markerSeen = $true
    }
    if ($markerSeen -and (Test-Path $frame) -and ((Get-Item $frame).Length -eq ($Width * $Height * 4))) { break }
    if ($proc.HasExited) { break }
}
Start-Sleep -Seconds 2
if (-not $proc.HasExited) { $proc.Kill(); $proc.WaitForExit(10000) | Out-Null }
Remove-Item Env:\BX_MEMDUMP, Env:\BX_VGA_DUMP -ErrorAction SilentlyContinue

if (-not (Test-Path $frame)) { Write-Output "CAPTURE FAILED: no BX_MEMDUMP frame"; exit 1 }
Write-Output ("frame: {0} ({1} bytes)" -f $frame, (Get-Item $frame).Length)

$png = Join-Path $repo ("docs/screenshots/{0}.png" -f $Tag)
& $python tools\raw2png.py $frame $png --width $Width --height $Height --bpp 32 2>&1 | Select-Object -Last 2
Write-Output ("png  : {0} ({1} bytes)" -f $png, (Get-Item $png).Length)
Write-Output "--- COM1 markers ---"
Get-Content $com1 | Select-String -Pattern "SSE42HV-BOOTMENU" | ForEach-Object { $_.Line }
