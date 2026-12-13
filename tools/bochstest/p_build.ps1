# PRIVATE build helper for the S3 wake-chain FINISH work (run_p.ps1).
#
# Syncs the repo driver sources into the EDK2 package tree, builds RELEASE from
# the working tree, saves the EFI as bochstest\Sse42HvDxe_<Tag>.efi and
# repackages the private container bochstest\lb_<Tag>.bin from lb_z.bin (kernel
# tail byte-for-byte).
#
# -Initrd none  : stock container (built-in initramfs) - normal-boot regression.
# -Initrd s3    : container carries the S3 test initrd (n_initrd.gz), so the
#                 guest's /init writes "mem" to /sys/power/state and the legacy
#                 FACS wake chain is exercised by the OS itself.
# -SkipBuild    : repack only, from bochstest\Sse42HvDxe_<EfiTag>.efi.
#
# The repo working tree is NOT modified.  The shared out\Sse42HvDxe_RELEASE.efi
# is snapshotted first and restored afterwards, so a private build never leaves
# a private artifact where the shared rig looks.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\p_build.ps1 -Tag p0
param(
  [string]$Tag = "p0",
  [string]$EfiTag = "",
  [string]$Target = "RELEASE",
  [ValidateSet("none", "s3")][string]$Initrd = "none",
  [ValidateSet("on", "off")][string]$WakeChain = "on",
  [ValidateSet("none", "no-publish")][string]$Variant = "none",
  [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$repo = Join-Path $root "work\Sse42HvDxe"
$pkg  = Join-Path $root "edkenv\edk2\Sse42Hv"
$b    = Join-Path $root "bochstest"
if ($EfiTag -eq "") { $EfiTag = $Tag }

$sharedEfi = Join-Path $root "out\Sse42HvDxe_$Target.efi"
$sharedBak = Join-Path $b "Sse42HvDxe_shared_backup_p.efi"
$haveBackup = Test-Path $sharedBak
if (-not $haveBackup -and (Test-Path $sharedEfi)) { Copy-Item $sharedEfi $sharedBak -Force }

# 0) optional initrd
$initrdPath = $null
if ($Initrd -eq "s3") {
  $env:PATH = "C:\Program Files\LLVM\bin;" + $env:PATH
  Push-Location $b
  try {
    & clang -target x86_64-unknown-linux-gnu -c -O2 -fno-pie -ffreestanding `
            -fno-builtin -fno-stack-protector -o n_init.o n_init.c
    if ($LASTEXITCODE -ne 0) { throw "clang failed for n_init.c" }
    & ld.lld -static -e _start -o n_init n_init.o
    if ($LASTEXITCODE -ne 0) { throw "ld.lld failed for n_init" }
    & python n_mkinitrd.py n_init n_initrd.gz
    if ($LASTEXITCODE -ne 0) { throw "n_mkinitrd.py failed" }
  } finally { Pop-Location }
  $initrdPath = Join-Path $b "n_initrd.gz"
}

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

$dscLine = Select-String -Path (Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc") -Pattern 'PcdSse42HvTestTriggerS3' | Select-Object -First 1
if ($dscLine.Line -notmatch 'FALSE') { throw "synced DSC has PcdSse42HvTestTriggerS3 not FALSE: $($dscLine.Line)" }

# A/B only: force the wake chain OFF in the SYNCED DSC (the repo DSC is untouched)
if ($WakeChain -eq "off") {
  $dscPath = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
  $txt = [System.IO.File]::ReadAllText($dscPath)
  $needle = 'gSse42HvTokenSpaceGuid.PcdSse42HvTestTriggerS3|FALSE'
  if (-not $txt.Contains($needle)) { throw "synced DSC: TestTriggerS3 line not found for the wake-chain-off override" }
  $txt = $txt.Replace($needle, $needle + "`r`n  gSse42HvTokenSpaceGuid.PcdSse42HvS3WakeChain|FALSE")
  [System.IO.File]::WriteAllText($dscPath, $txt)
  Write-Output "synced DSC: PcdSse42HvS3WakeChain|FALSE (A/B build)"
}

# A/B only: drop the new AcpiPublishToContext() re-apply in the SYNCED Vmx.c
if ($Variant -eq "no-publish") {
  $vpath = Join-Path $pkg "Sse42HvDxe\Vmx.c"
  $vtxt = [System.IO.File]::ReadAllText($vpath)
  if (-not $vtxt.Contains("  Sse42HvAcpiPublishToContext (Ctx);")) { throw "synced Vmx.c: publish call not found" }
  $vtxt = $vtxt.Replace("  Sse42HvAcpiPublishToContext (Ctx);", "  // A/B: publish-to-context call removed")
  [System.IO.File]::WriteAllText($vpath, $vtxt)
  Write-Output "synced Vmx.c: Sse42HvAcpiPublishToContext() call REMOVED (A/B build)"
}

try {
  # 2) build (or reuse a private EFI copy for a repack only)
  if ($SkipBuild) {
    $efi = Join-Path $b "Sse42HvDxe_$EfiTag.efi"
    if (-not (Test-Path $efi)) { throw "SkipBuild: $efi does not exist" }
  } else {
    $efiBefore = if (Test-Path $sharedEfi) { (Get-Item $sharedEfi).LastWriteTimeUtc } else { [datetime]::MinValue }
    $buildStart = (Get-Date).ToUniversalTime()
    & powershell -ExecutionPolicy Bypass -File (Join-Path $root "tools\build_efi.ps1") -Target $Target
    $efi = Join-Path $root "out\Sse42HvDxe_$Target.efi"
    if (-not (Test-Path $efi)) { throw "build produced no $efi (see edkenv\edk2\build_$Target.txt)" }
    #
    # A native command's non-zero exit does not stop PowerShell here, and the
    # shared artifact from the PREVIOUS build survives a failed build - which is
    # exactly how a stale 7a00efe binary got packaged once.  Fail loudly instead.
    #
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
  }
  $hv = [System.IO.File]::ReadAllBytes($efi)

  # 3) private copies
  $tagEfi = if ($SkipBuild) { $efi } else { Join-Path $b "Sse42HvDxe_$Tag.efi" }
  if (-not $SkipBuild) { Copy-Item $efi $tagEfi -Force }
  $h = (Get-FileHash $tagEfi -Algorithm SHA256).Hash

  # 4) repackage the container from lb_z.bin
  $base = Join-Path $b "lb_z.bin"
  $bi = [System.IO.File]::ReadAllBytes($base)
  $hvOld = [BitConverter]::ToUInt32($bi, 4)
  $kLen  = [BitConverter]::ToUInt32($bi, 8)
  $iOld  = [BitConverter]::ToUInt32($bi, 12)
  $tail  = New-Object byte[] ($kLen + $iOld)
  [Array]::Copy($bi, (16 + $hvOld), $tail, 0, ($kLen + $iOld))
  $kern  = New-Object byte[] $kLen
  [Array]::Copy($tail, 0, $kern, 0, $kLen)

  $ird = if ($initrdPath) { [System.IO.File]::ReadAllBytes($initrdPath) } else { New-Object byte[] 0 }

  #
  # The Linux boot protocol only honours a bootloader-provided initrd when
  # boot_params.hdr.type_of_loader != 0.  Patch the setup header (offset 0x210)
  # only for the containers that actually carry an initrd.
  #
  if ($ird.Length -gt 0) {
    $oldTol = $kern[0x210]
    $kern[0x210] = 0xFF
    Write-Output ("kernel setup header: type_of_loader 0x{0:x2} -> 0xff (initrd honoured)" -f $oldTol)
  }

  $outC = Join-Path $b "lb_$Tag.bin"
  $fs = [System.IO.File]::Create($outC)
  try {
    $fs.Write([System.Text.Encoding]::ASCII.GetBytes("SSE4"), 0, 4)
    $hdr = New-Object byte[] 12
    [Array]::Copy([BitConverter]::GetBytes([UInt32]$hv.Length), 0, $hdr, 0, 4)
    [Array]::Copy([BitConverter]::GetBytes([UInt32]$kLen), 0, $hdr, 4, 4)
    [Array]::Copy([BitConverter]::GetBytes([UInt32]$ird.Length), 0, $hdr, 8, 4)
    $fs.Write($hdr, 0, 12)
    $fs.Write($hv, 0, $hv.Length)
    $fs.Write($kern, 0, $kern.Length)
    if ($ird.Length -gt 0) { $fs.Write($ird, 0, $ird.Length) }
  } finally { $fs.Dispose() }
  $hc = (Get-FileHash $outC -Algorithm SHA256).Hash

  Write-Output ("driver    : {0}  {1:N0} B  sha256={2}" -f $tagEfi, $hv.Length, $h)
  Write-Output ("container : {0}  {1:N0} B  sha256={2} (initrd {3:N0} B)" -f $outC, (Get-Item $outC).Length, $hc, $ird.Length)
} finally {
  # 5) restore the shared baseline artifact (only if this invocation took the backup)
  if (-not $haveBackup -and (Test-Path $sharedBak)) { Copy-Item $sharedBak $sharedEfi -Force }
}
