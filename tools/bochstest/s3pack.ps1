# TEST-ONLY container repack for the 2-CPU S3 investigation.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\s3pack.ps1 -Tag s3i1
#   powershell -ExecutionPolicy Bypass -File bochstest\s3pack.ps1 -Tag s3i1 -Base lb_apfix4_prod.bin
#
# Takes Sse42HvDxe_<Tag>.efi (already built by winfix_build.ps1) and repacks
# lb_<Tag>.bin around the kernel/initrd tail of -Base.  The tail is kept byte
# for byte: the S3 initrd container (lb_apfix4.bin) carries the test initrd
# whose /init selects "deep" and writes "mem" to /sys/power/state; the prod
# container (lb_apfix4_prod.bin) carries no initrd.
param(
  [Parameter(Mandatory = $true)][string]$Tag,
  [string]$Base = "lb_apfix4.bin",
  [string]$Root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
)
$ErrorActionPreference = "Stop"
$b = Join-Path $Root "bochstest"
$efiPath = Join-Path $b "Sse42HvDxe_$Tag.efi"
$basePath = Join-Path $b $Base
if (-not (Test-Path $efiPath)) { throw "missing $efiPath" }
if (-not (Test-Path $basePath)) { throw "missing $basePath" }

$hv = [IO.File]::ReadAllBytes($efiPath)
$bi = [IO.File]::ReadAllBytes($basePath)
if ([Text.Encoding]::ASCII.GetString($bi, 0, 4) -ne "SSE4") { throw "base is not a container" }
$hvOld = [BitConverter]::ToUInt32($bi, 4)
$kLen  = [BitConverter]::ToUInt32($bi, 8)
$iLen  = [BitConverter]::ToUInt32($bi, 12)
$tail  = New-Object byte[] ($kLen + $iLen)
[Array]::Copy($bi, (16 + $hvOld), $tail, 0, ($kLen + $iLen))

$outC = Join-Path $b "lb_$Tag.bin"
$fs = [IO.File]::Create($outC)
try {
  $fs.Write([Text.Encoding]::ASCII.GetBytes("SSE4"), 0, 4)
  $hdr = New-Object byte[] 12
  [Array]::Copy([BitConverter]::GetBytes([UInt32]$hv.Length), 0, $hdr, 0, 4)
  [Array]::Copy([BitConverter]::GetBytes([UInt32]$kLen), 0, $hdr, 4, 4)
  [Array]::Copy([BitConverter]::GetBytes([UInt32]$iLen), 0, $hdr, 8, 4)
  $fs.Write($hdr, 0, 12)
  $fs.Write($hv, 0, $hv.Length)
  $fs.Write($tail, 0, $tail.Length)
} finally { $fs.Dispose() }

$kernelHash = (Get-FileHash -InputStream ([IO.MemoryStream]::new($tail, 0, $kLen)) -Algorithm SHA256).Hash
Write-Output ("driver    : {0}  {1:N0} B  sha256={2}" -f $efiPath, $hv.Length, (Get-FileHash $efiPath -Algorithm SHA256).Hash)
Write-Output ("container : {0}  {1:N0} B  sha256={2}" -f $outC, (Get-Item $outC).Length, (Get-FileHash $outC -Algorithm SHA256).Hash)
Write-Output ("base tail : {0} k={1} i={2} kernel-sha={3}" -f $Base, $kLen, $iLen, $kernelHash.Substring(0, 16))
