# Build the AP-trampoline cache rig as a 1.44 MiB floppy image.
#
#   .\build.ps1 [-Nasm <path to nasm.exe>] [-OutDir <scratch directory>]
#
# The stage 2 is apcache.asm (ORG 0x8000, <= 8 KiB: the boot sector loads 16
# sectors to 0x8000).  boot.asm is the stage 1 used by the DR7 rig: it loads
# LBA 1..16 to 0x8000 and jumps there.
param(
    [string]$Nasm = "nasm.exe",
    [string]$OutDir = ""
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$out = if ($OutDir -ne "") { [IO.Path]::GetFullPath($OutDir) } else { Join-Path $root "out" }
New-Item -ItemType Directory -Force $out | Out-Null

& $Nasm -f bin -o (Join-Path $out "boot.bin") (Join-Path $root "boot.asm")
if ($LASTEXITCODE) { throw "nasm failed on boot.asm" }
& $Nasm -f bin -o (Join-Path $out "apcache.bin") (Join-Path $root "apcache.asm")
if ($LASTEXITCODE) { throw "nasm failed on apcache.asm" }

$stage2 = [IO.File]::ReadAllBytes((Join-Path $out "apcache.bin"))
if ($stage2.Length -gt 8192) { throw "stage 2 is $($stage2.Length) bytes; the boot sector loads only 8192" }
$img = New-Object byte[] 1474560
[IO.File]::ReadAllBytes((Join-Path $out "boot.bin")).CopyTo($img, 0)
$stage2.CopyTo($img, 512)
[IO.File]::WriteAllBytes((Join-Path $out "apcache.img"), $img)

Get-FileHash (Join-Path $out "apcache.img"), (Join-Path $out "apcache.bin"),
             (Join-Path $root "apcache.asm") -Algorithm SHA256 |
    Format-Table Hash, Path -AutoSize
