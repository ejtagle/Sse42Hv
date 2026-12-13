# PRIVATE build helper for the S3 wake-chain work (run_n.ps1).
#
# Syncs the repo driver sources into the EDK2 package tree, builds RELEASE,
# saves the EFI as bochstest\Sse42HvDxe_<Tag>.efi and repackages the private
# container bochstest\lb_<Tag>.bin from lb_z.bin (kernel tail byte-for-byte).
#
# -Initrd none  : iLen = 0, i.e. the stock container (built-in initramfs) - the
#                 normal-boot / regression rig.
# -Initrd s3    : the container carries the S3 test initrd (n_initrd.gz) so the
#                 guest's /init writes "mem" to /sys/power/state.
#
# The repo working tree is NOT modified.  The shared out\Sse42HvDxe_RELEASE.efi
# is snapshotted first and restored afterwards, so a private build never leaves
# a private artifact where the shared rig looks.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\n_build.ps1 -Tag n1 -Initrd s3
param(
  [string]$Tag = "n1",
  [string]$Target = "RELEASE",
  [ValidateSet("none", "s3")][string]$Initrd = "none",
  [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$repo = Join-Path $root "work\Sse42HvDxe"
$pkg  = Join-Path $root "edkenv\edk2\Sse42Hv"
$b    = Join-Path $root "bochstest"

$sharedEfi = Join-Path $root "out\Sse42HvDxe_$Target.efi"
$sharedBak = Join-Path $b "Sse42HvDxe_shared_backup.efi"
if (Test-Path $sharedEfi) { Copy-Item $sharedEfi $sharedBak -Force }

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

try {
  # 2) build (or reuse the private copy of the driver for a repack only)
  if ($SkipBuild) {
    $efi = Join-Path $b "Sse42HvDxe_$Tag.efi"
    if (-not (Test-Path $efi)) { throw "SkipBuild: $efi does not exist" }
  } else {
    & powershell -ExecutionPolicy Bypass -File (Join-Path $root "tools\build_efi.ps1") -Target $Target
    $efi = Join-Path $root "out\Sse42HvDxe_$Target.efi"
    if (-not (Test-Path $efi)) { throw "build produced no $efi (see edkenv\edk2\build_$Target.txt)" }
  }
  $hv = [System.IO.File]::ReadAllBytes($efi)

  # 3) private copies
  $tagEfi = Join-Path $b "Sse42HvDxe_$Tag.efi"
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
  # boot_params.hdr.type_of_loader != 0 (arch/x86/kernel/setup.c
  # early_reserve_initrd/reserve_initrd).  The harness copies the setup header
  # out of the bzImage verbatim, and the kernel is built with type_of_loader=0,
  # so an external initrd is silently ignored.  0xFF = "unknown bootloader" is
  # the protocol's own value for this; patch the setup header (offset 0x210) only
  # for the containers that actually carry an initrd.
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
  # 5) restore the shared baseline artifact
  if (Test-Path $sharedBak) { Copy-Item $sharedBak $sharedEfi -Force }
}
