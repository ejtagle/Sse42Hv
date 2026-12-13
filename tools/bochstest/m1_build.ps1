# PRIVATE build helper for the M1 S3 wake-vector experiment (run_m1.ps1).
#
# Syncs the repo driver sources into the EDK2 package tree, flips the
# synced DSC's PcdSse42HvTestTriggerS3 to TRUE (test build only), rebuilds
# RELEASE, saves the EFI as bochstest\Sse42HvDxe_m1.efi and repackages the
# private container bochstest\lb_m1.bin from lb_z.bin (kernel tail copied
# byte-for-byte).  The repo working tree is NOT touched by this script; the
# synced DSC is restored to FALSE and the shared out\Sse42HvDxe_RELEASE.efi
# is restored to its pre-build bytes at the end.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\m1_build.ps1
param(
  [string]$Tag = "m1",
  [string]$Target = "RELEASE"
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$repo = Join-Path $root "work\Sse42HvDxe"
$pkg  = Join-Path $root "edkenv\edk2\Sse42Hv"
$b    = Join-Path $root "bochstest"

# 1) sync driver sources (the EDK2 tree holds a copy, not a link)
$exts = @("*.c", "*.h", "*.S", "*.asm", "*.inf", "*.dsc", "*.dec")
foreach ($e in $exts) {
  Get-ChildItem (Join-Path $repo $e) -File | ForEach-Object {
    Copy-Item $_.FullName (Join-Path $pkg "Sse42HvDxe") -Force
  }
}
#
# The driver is modular: hw/vmx/, hw/emu/, hw/cpuid/, hw/s3/, hw/guest/,
# hw/platform/, hw/gfx/ and the AMD-V backend in hw/svm/.  EDK II modules
# have no subdirectories and the INF lists bare names, so every module
# tree is staged flat next to the root sources (the rule
# .github/scripts/build-profiles.ps1 uses).  A tree this checkout does not
# have is skipped, so a partial tree still builds the modules it has.
foreach ($moduleDir in @("vmx", "emu", "cpuid", "s3", "guest", "platform", "gfx", "svm")) {
    $moduleSrc = Join-Path (Join-Path $repo "hw") $moduleDir
    if (Test-Path $moduleSrc) {
        Get-ChildItem $moduleSrc -File | ForEach-Object {
            Copy-Item $_.FullName (Join-Path $pkg "Sse42HvDxe") -Force
        }
    }
}
Get-ChildItem (Join-Path $repo "Sse42HvSerialLib") -File | ForEach-Object {
  Copy-Item $_.FullName (Join-Path $pkg "Sse42HvSerialLib") -Force
}
Copy-Item (Join-Path $repo "harness\SelfTest.c")        (Join-Path $pkg "SelfTest") -Force
Copy-Item (Join-Path $repo "harness\SelfTest.inf")      (Join-Path $pkg "SelfTest") -Force
Copy-Item (Join-Path $repo "harness\BootProtocolAsm.S") (Join-Path $pkg "SelfTest") -Force

# 2) flip the test PCD in the SYNCED DSC only
$dsc = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
$dscText = [System.IO.File]::ReadAllText($dsc)
$newDsc = $dscText -replace 'PcdSse42HvTestTriggerS3\|FALSE', 'PcdSse42HvTestTriggerS3|TRUE'
if ($newDsc -notmatch 'PcdSse42HvTestTriggerS3\|TRUE') { throw "could not flip PcdSse42HvTestTriggerS3 in $dsc" }
[System.IO.File]::WriteAllText($dsc, $newDsc)

try {
  # 3) build
  & powershell -ExecutionPolicy Bypass -File (Join-Path $root "tools\build_efi.ps1") -Target $Target
  $efi = Join-Path $root "out\Sse42HvDxe_$Target.efi"
  if (-not (Test-Path $efi)) { throw "build produced no $efi (see edkenv\edk2\build_$Target.txt)" }
  $hv = [System.IO.File]::ReadAllBytes($efi)

  # 4) keep a private copy of the driver
  $pre = Join-Path $b "Sse42HvDxe_PRE_m1.efi"
  if (-not (Test-Path $pre)) { throw "bochstest\Sse42HvDxe_PRE_m1.efi missing (pre-build snapshot)" }
  $tagEfi = Join-Path $b "Sse42HvDxe_$Tag.efi"
  Copy-Item $efi $tagEfi -Force
  $h = (Get-FileHash $tagEfi -Algorithm SHA256).Hash

  # 5) repackage the container from lb_z.bin: keep the verified kernel tail
  #    byte-for-byte, substitute only the hypervisor payload.
  $base = Join-Path $b "lb_z.bin"
  $bi = [System.IO.File]::ReadAllBytes($base)
  $hvOld = [BitConverter]::ToUInt32($bi, 4)
  $kLen  = [BitConverter]::ToUInt32($bi, 8)
  $iLen  = [BitConverter]::ToUInt32($bi, 12)
  $tail  = New-Object byte[] ($kLen + $iLen)
  [Array]::Copy($bi, (16 + $hvOld), $tail, 0, ($kLen + $iLen))

  $outC = Join-Path $b "lb_$Tag.bin"
  $fs = [System.IO.File]::Create($outC)
  try {
    $fs.Write([System.Text.Encoding]::ASCII.GetBytes("SSE4"), 0, 4)
    $hdr = New-Object byte[] 12
    [Array]::Copy([BitConverter]::GetBytes([UInt32]$hv.Length), 0, $hdr, 0, 4)
    [Array]::Copy([BitConverter]::GetBytes([UInt32]$kLen), 0, $hdr, 4, 4)
    [Array]::Copy([BitConverter]::GetBytes([UInt32]$iLen), 0, $hdr, 8, 4)
    $fs.Write($hdr, 0, 12)
    $fs.Write($hv, 0, $hv.Length)
    $fs.Write($tail, 0, $tail.Length)
  } finally { $fs.Dispose() }
  $hc = (Get-FileHash $outC -Algorithm SHA256).Hash

  Write-Output ("driver    : {0}  {1:N0} B  sha256={2}" -f $tagEfi, $hv.Length, $h)
  Write-Output ("container : {0}  {1:N0} B  sha256={2}" -f $outC, (Get-Item $outC).Length, $hc)
} finally {
  # 6) restore the synced DSC and the shared baseline artifact
  Copy-Item (Join-Path $repo "Sse42HvDxe.dsc") (Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc") -Force
  Copy-Item (Join-Path $b "Sse42HvDxe_PRE_m1.efi") (Join-Path $root "out\Sse42HvDxe_RELEASE.efi") -Force
  Write-Output ("restored  : synced DSC FALSE, shared out\Sse42HvDxe_RELEASE.efi sha256={0}" -f (Get-FileHash (Join-Path $root "out\Sse42HvDxe_RELEASE.efi") -Algorithm SHA256).Hash)
}
