# PRIVATE build helper for the S3-trigger re-verification (run_v.ps1).
# Syncs the repo driver sources into the EDK2 package tree, rebuilds RELEASE,
# saves the EFI as a private test artifact, repackages the container as
# bochstest\lb_v.bin (kernel+initrd tail copied byte-for-byte from the verified
# baseline container lb_u.bin), and finally restores the shared
# out\Sse42HvDxe_RELEASE.efi so the baseline artifact is untouched.
#   powershell -ExecutionPolicy Bypass -File bochstest\v_build.ps1 [-Target RELEASE]
param([string]$Target = "RELEASE")

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$repo = Join-Path $root "work\Sse42HvDxe"
$pkg  = Join-Path $root "edkenv\edk2\Sse42Hv"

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

# sanity: the synced DSC must carry the test trigger PCD = TRUE
$dscLine = Select-String -Path (Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc") -Pattern 'PcdSse42HvTestTriggerS3' | Select-Object -First 1
if ($dscLine.Line -notmatch 'TRUE') { throw "synced DSC does not have PcdSse42HvTestTriggerS3|TRUE: $($dscLine.Line)" }

# 2) build
& powershell -ExecutionPolicy Bypass -File (Join-Path $root "tools\build_efi.ps1") -Target $Target
$efi = Join-Path $root "out\Sse42HvDxe_$Target.efi"
if (-not (Test-Path $efi)) { throw "build produced no $efi (see edkenv\edk2\build_$Target.txt)" }
$hv = [System.IO.File]::ReadAllBytes($efi)

# 3) keep a private copy of the test driver
$testEfi = Join-Path $root "bochstest\Sse42HvDxe_S3TEST_v.efi"
Copy-Item $efi $testEfi -Force
$h = (Get-FileHash $testEfi -Algorithm SHA256).Hash

# 4) repackage the container: keep the verified kernel tail byte-for-byte,
#    substitute only the hypervisor payload.
$base = Join-Path $root "bochstest\lb_u.bin"
$b = [System.IO.File]::ReadAllBytes($base)
$hvOld = [BitConverter]::ToUInt32($b, 4)
$kLen  = [BitConverter]::ToUInt32($b, 8)
$iLen  = [BitConverter]::ToUInt32($b, 12)
$tail  = New-Object byte[] ($kLen + $iLen)
[Array]::Copy($b, (16 + $hvOld), $tail, 0, ($kLen + $iLen))

$outC = Join-Path $root "bochstest\lb_v.bin"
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

# 5) restore the shared baseline artifact
Copy-Item (Join-Path $root "bochstest\Sse42HvDxe_HEAD_v.efi") $efi -Force

Write-Output ("driver    : {0}  {1:N0} B  sha256={2}" -f $testEfi, $hv.Length, $h)
Write-Output ("container : {0}  {1:N0} B  sha256={2}" -f $outC, (Get-Item $outC).Length, $hc)
Write-Output ("restored  : {0}  sha256={1}" -f $efi, (Get-FileHash $efi -Algorithm SHA256).Hash)
