# PRIVATE build helper for the PM1a_CNT deferral fix (run_x.ps1).
#
# Syncs the repo driver sources into the EDK2 package tree, rebuilds RELEASE,
# saves the EFI as bochstest\Sse42HvDxe_<Tag>_x.efi and repackages the private
# container bochstest\lb_x<tag>.bin: the verified kernel+initrd tail of
# lb_u.bin is copied byte-for-byte, only the hypervisor payload changes.
# Finally restores the shared out\Sse42HvDxe_RELEASE.efi so the shared
# baseline artifact is untouched.
#   powershell -ExecutionPolicy Bypass -File bochstest\x_build.ps1 -Tag base
#   powershell -ExecutionPolicy Bypass -File bochstest\x_build.ps1 -Tag s3 -Expect TRUE
param(
  [string]$Tag = "base",
  [string]$Target = "RELEASE",
  [string]$Expect = "FALSE"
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

# sanity: the synced DSC must carry the expected test-trigger PCD value
$dscLine = Select-String -Path (Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc") -Pattern 'PcdSse42HvTestTriggerS3' | Select-Object -First 1
if ($dscLine.Line -notmatch $Expect) { throw "synced DSC does not have PcdSse42HvTestTriggerS3|$Expect : $($dscLine.Line)" }

# 2) build
& powershell -ExecutionPolicy Bypass -File (Join-Path $root "tools\build_efi.ps1") -Target $Target
$efi = Join-Path $root "out\Sse42HvDxe_$Target.efi"
if (-not (Test-Path $efi)) { throw "build produced no $efi (see edkenv\edk2\build_$Target.txt)" }
$hv = [System.IO.File]::ReadAllBytes($efi)

# 3) keep a private copy of the driver
if (-not (Test-Path (Join-Path $b "Sse42HvDxe_PRE_x.efi"))) {
  throw "bochstest\Sse42HvDxe_PRE_x.efi missing (pre-build shared artifact snapshot)"
}
$tagEfi = Join-Path $b "Sse42HvDxe_${Tag}_x.efi"
Copy-Item $efi $tagEfi -Force
$h = (Get-FileHash $tagEfi -Algorithm SHA256).Hash

# 4) repackage the container: keep the verified kernel tail byte-for-byte,
#    substitute only the hypervisor payload.
$base = Join-Path $b "lb_u.bin"
$bi = [System.IO.File]::ReadAllBytes($base)
$hvOld = [BitConverter]::ToUInt32($bi, 4)
$kLen  = [BitConverter]::ToUInt32($bi, 8)
$iLen  = [BitConverter]::ToUInt32($bi, 12)
$tail  = New-Object byte[] ($kLen + $iLen)
[Array]::Copy($bi, (16 + $hvOld), $tail, 0, ($kLen + $iLen))

$outC = Join-Path $b ("lb_x" + $(if ($Tag -eq "base") { "" } else { "_$Tag" }) + ".bin")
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
Copy-Item (Join-Path $b "Sse42HvDxe_PRE_x.efi") $efi -Force

Write-Output ("driver    : {0}  {1:N0} B  sha256={2}" -f $tagEfi, $hv.Length, $h)
Write-Output ("container : {0}  {1:N0} B  sha256={2}" -f $outC, (Get-Item $outC).Length, $hc)
Write-Output ("restored  : {0}  sha256={1}" -f $efi, (Get-FileHash $efi -Algorithm SHA256).Hash)
