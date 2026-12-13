# PRIVATE build helper for the PI-S3-CYCLE regression on OVMF (run_p.ps1).
#
# Builds a TEST-ONLY image: PcdSse42HvTestTriggerS3=TRUE so the driver itself
# requests ACPI S3 at ReadyToBoot and OVMF's own PI resume path (S3Resume2Pei +
# boot-script executor) re-arms the hypervisor.  Nothing in the repo working
# tree is modified: the flip and the optional direct-call patch are applied to
# the SYNCED copy under edkenv\edk2 only, and restored in the finally block.
#
# -DirectTrigger: also invoke S3TestTriggerS3() directly at the end of the
# ReadyToBoot callback and disable the 40 ms one-shot timer.  Needed only if the
# timer turns out not to be dispatched on this rig.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\p_build_test.ps1 -Tag pt
param(
  [string]$Tag = "pt",
  [string]$Target = "RELEASE",
  [switch]$DirectTrigger
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$repo = Join-Path $root "work\Sse42HvDxe"
$pkg  = Join-Path $root "edkenv\edk2\Sse42Hv"
$b    = Join-Path $root "bochstest"

$sharedEfi = Join-Path $root "out\Sse42HvDxe_$Target.efi"
$sharedBak = Join-Path $b "Sse42HvDxe_shared_backup_p.efi"
$haveBackup = Test-Path $sharedBak
if (-not $haveBackup -and (Test-Path $sharedEfi)) { Copy-Item $sharedEfi $sharedBak -Force }

# 1) sync driver sources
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

# 3) optional: direct trigger at the end of ReadyToBoot, timer disabled
if ($DirectTrigger) {
  $dxe = Join-Path $pkg "Sse42HvDxe\DxeMain.c"
  $dxeText = [System.IO.File]::ReadAllText($dxe)
  $needle = 'if (FeaturePcdGet (PcdSse42HvTestTriggerS3) && gVmxContext[0].S3Armed) {'
  $pos = $dxeText.IndexOf($needle)
  if ($pos -lt 0) { throw "synced DxeMain.c: test-trigger block not found (pattern moved?)" }
  if ($dxeText.IndexOf($needle, $pos + 1) -ge 0) { throw "synced DxeMain.c: test-trigger pattern is not unique" }
  $direct = @'
  //
  // TEST-ONLY DIRECT TRIGGER (p_build_test.ps1 -DirectTrigger): the 40 ms
  // one-shot timer below is not dispatched on this rig, so the suspend is
  // requested here, at the end of our ReadyToBoot callback.  OVMF publishes no
  // FACS waking vector ("Waking Vector = 0"), so nothing depends on
  // AcpiS3ContextSave having already run for THIS rig.
  //
  if (FeaturePcdGet (PcdSse42HvTestTriggerS3) && gVmxContext[0].S3Armed) {
    DEBUG ((DEBUG_INFO, "[Sse42Hv] S3 test: DIRECT trigger from ReadyToBoot (timer disabled)\n"));
    S3TestTriggerS3 ();
  }
  if (0 && gVmxContext[0].S3Armed) {
'@
  $dxeText = $dxeText.Remove($pos, $needle.Length).Insert($pos, $direct)
  [System.IO.File]::WriteAllText($dxe, $dxeText)
}

try {
  $efiBefore = if (Test-Path $sharedEfi) { (Get-Item $sharedEfi).LastWriteTimeUtc } else { [datetime]::MinValue }
  $buildStart = (Get-Date).ToUniversalTime()
  & powershell -ExecutionPolicy Bypass -File (Join-Path $root "tools\build_efi.ps1") -Target $Target
  $efi = Join-Path $root "out\Sse42HvDxe_$Target.efi"
  if (-not (Test-Path $efi)) { throw "build produced no $efi (see edkenv\edk2\build_$Target.txt)" }
  $logTxt = Join-Path $root "edkenv\edk2\build_$Target.txt"
  $built  = (Get-Item $efi).LastWriteTimeUtc
  $failed = $false
  if (Test-Path $logTxt) {
    $tailLines = Get-Content $logTxt -Tail 25
    if (($tailLines | Select-String -SimpleMatch '- Failed -').Count -gt 0) { $failed = $true }
  }
  if ($failed -or $built -lt $buildStart.AddSeconds(-2) -or $built -le $efiBefore) {
    throw "BUILD FAILED (artifact not refreshed): see $logTxt"
  }

  $hv = [System.IO.File]::ReadAllBytes($efi)
  $tagEfi = Join-Path $b "Sse42HvDxe_$Tag.efi"
  Copy-Item $efi $tagEfi -Force

  # repack the container from lb_z.bin: kernel tail byte-for-byte, no initrd
  $base = Join-Path $b "lb_z.bin"
  $bi = [System.IO.File]::ReadAllBytes($base)
  $hvOld = [BitConverter]::ToUInt32($bi, 4)
  $kLen  = [BitConverter]::ToUInt32($bi, 8)
  $iOld  = [BitConverter]::ToUInt32($bi, 12)
  $tail  = New-Object byte[] ($kLen + $iOld)
  [Array]::Copy($bi, (16 + $hvOld), $tail, 0, ($kLen + $iOld))
  $outC = Join-Path $b "lb_$Tag.bin"
  $fs = [System.IO.File]::Create($outC)
  try {
    $fs.Write([System.Text.Encoding]::ASCII.GetBytes("SSE4"), 0, 4)
    $hdr = New-Object byte[] 12
    [Array]::Copy([BitConverter]::GetBytes([UInt32]$hv.Length), 0, $hdr, 0, 4)
    [Array]::Copy([BitConverter]::GetBytes([UInt32]$kLen), 0, $hdr, 4, 4)
    [Array]::Copy([BitConverter]::GetBytes([UInt32]$iOld), 0, $hdr, 8, 4)
    $fs.Write($hdr, 0, 12)
    $fs.Write($hv, 0, $hv.Length)
    $fs.Write($tail, 0, $tail.Length)
  } finally { $fs.Dispose() }

  Write-Output ("driver    : {0}  {1:N0} B  sha256={2}" -f $tagEfi, $hv.Length, (Get-FileHash $tagEfi -Algorithm SHA256).Hash)
  Write-Output ("container : {0}  {1:N0} B  sha256={2}" -f $outC, (Get-Item $outC).Length, (Get-FileHash $outC -Algorithm SHA256).Hash)
} finally {
  # 4) restore the synced copies (repo tree is never touched) and the shared artifact
  Copy-Item (Join-Path $repo "Sse42HvDxe.dsc") (Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc") -Force
  Copy-Item (Join-Path $repo "DxeMain.c")      (Join-Path $pkg "Sse42HvDxe\DxeMain.c") -Force
  if ($haveBackup) { Copy-Item $sharedBak $sharedEfi -Force }
}
