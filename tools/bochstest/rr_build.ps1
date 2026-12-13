# PRIVATE build helper for the S3-cluster work (rr = "remaining defects").
#
# Syncs the repo driver sources into the EDK2 package tree, optionally overrides
# the TEST-ONLY PCDs in the SYNCED DSC (the repo DSC is never modified), builds
# RELEASE, saves the EFI as bochstest\Sse42HvDxe_<Tag>.efi and repackages the
# private container bochstest\lb_<Tag>.bin from lb_z.bin (the verified kernel
# tail is copied byte-for-byte; only the injected hypervisor image changes).
#
#   -Initrd none  : stock container (built-in initramfs) - normal-boot rigs.
#   -Initrd s3    : container carries the S3 test initrd (n_initrd.gz), so the
#                   guest's /init writes "mem" to /sys/power/state and the OS
#                   itself drives the suspend/resume cycle.
#
#   -Test default       : production PCDs (every test PCD FALSE)
#   -Test trigger       : PcdSse42HvTestTriggerS3 TRUE  (PI S3 cycle)
#   -Test x2apic        : PcdSse42HvForceX2ApicPlatform + PcdSse42HvApicTrace TRUE
#   -Test all           : both of the above
#
# The shared out\Sse42HvDxe_RELEASE.efi is snapshotted first and restored
# afterwards, so a private test build never leaves a test artifact where the
# shared rig / docs look.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\rr_build.ps1 -Tag rr1
param(
  [string]$Tag = "rr1",
  [ValidateSet("none", "s3")][string]$Initrd = "none",
  [ValidateSet("default", "trigger", "x2apic", "all", "apictrace")][string]$Test = "default",
  [string]$EfiTag = "",
  [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$repo = Join-Path $root "work\Sse42HvDxe"
$pkg  = Join-Path $root "edkenv\edk2\Sse42Hv"
$b    = Join-Path $root "bochstest"

$sharedEfi = Join-Path $root "out\Sse42HvDxe_RELEASE.efi"
$sharedBak = Join-Path $b "Sse42HvDxe_shared_backup_rr.efi"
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

$dscPath = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
$dscTxt  = [System.IO.File]::ReadAllText($dscPath)

# The repo DSC must stay at the production state; the test overrides are applied
# to this synced copy only.
if ($dscTxt -notmatch 'gSse42HvTokenSpaceGuid\.PcdSse42HvTestTriggerS3\|FALSE') {
  throw "synced DSC: PcdSse42HvTestTriggerS3|FALSE line not found"
}

function SetPcd([string]$name, [string]$value) {
  $script:dscTxt = [regex]::Replace($script:dscTxt,
    "gSse42HvTokenSpaceGuid\.$name\|\w+", "gSse42HvTokenSpaceGuid.$name|$value")
}

if ($Test -eq "trigger" -or $Test -eq "all") {
  SetPcd "PcdSse42HvTestTriggerS3" "TRUE"
  Write-Output "synced DSC: PcdSse42HvTestTriggerS3|TRUE"
}
if ($Test -eq "apictrace") {
  SetPcd "PcdSse42HvApicTrace" "TRUE"
  Write-Output "synced DSC: PcdSse42HvApicTrace|TRUE"
}
if ($Test -eq "x2apic" -or $Test -eq "all") {
  SetPcd "PcdSse42HvForceX2ApicPlatform" "TRUE"
  SetPcd "PcdSse42HvApicTrace" "TRUE"
  Write-Output "synced DSC: PcdSse42HvForceX2ApicPlatform|TRUE, PcdSse42HvApicTrace|TRUE"
}
# Only touch the DSC when its content actually changes: a timestamp-only write
# makes EDK2 regenerate every autogen file and rebuild the world.
if ([System.IO.File]::ReadAllText($dscPath) -ne $dscTxt) {
  [System.IO.File]::WriteAllText($dscPath, $dscTxt)
  Write-Output "synced DSC updated"
} else {
  Write-Output "synced DSC unchanged (production PCDs)"
}

try {
  if (-not $SkipBuild) {
    $efiBefore = if (Test-Path $sharedEfi) { (Get-Item $sharedEfi).LastWriteTimeUtc } else { [datetime]::MinValue }
    $buildStart = (Get-Date).ToUniversalTime()
    & powershell -ExecutionPolicy Bypass -File (Join-Path $root "tools\build_efi.ps1") -Target RELEASE
    $efi = Join-Path $root "out\Sse42HvDxe_RELEASE.efi"
    if (-not (Test-Path $efi)) { throw "build produced no $efi (see edkenv\edk2\build_RELEASE.txt)" }
    $logTxt = Join-Path $root "edkenv\edk2\build_RELEASE.txt"
    $built  = (Get-Item $efi).LastWriteTimeUtc
    $failed = $false
    if (Test-Path $logTxt) {
      $tailLines = Get-Content $logTxt -Tail 25
      if (($tailLines | Select-String -SimpleMatch '- Failed -').Count -gt 0) { $failed = $true }
    }
    if ($failed -or $built -lt $buildStart.AddSeconds(-2) -or $built -le $efiBefore) {
      throw "BUILD FAILED (artifact not refreshed): see $logTxt"
    }
  } else {
    $efi = if ($EfiTag -ne "") { Join-Path $b "Sse42HvDxe_$EfiTag.efi" } else { $sharedEfi }
    if (-not (Test-Path $efi)) { throw "SkipBuild: $efi does not exist" }
  }
  $hv = [System.IO.File]::ReadAllBytes($efi)

  # 2) private copies
  $tagEfi = Join-Path $b "Sse42HvDxe_$Tag.efi"
  Copy-Item $efi $tagEfi -Force
  $h = (Get-FileHash $tagEfi -Algorithm SHA256).Hash

  # 3) repackage the container from lb_z.bin
  $base = Join-Path $b "lb_z.bin"
  $bi   = [System.IO.File]::ReadAllBytes($base)
  $hvOld = [BitConverter]::ToUInt32($bi, 4)
  $kLen  = [BitConverter]::ToUInt32($bi, 8)
  $iOld  = [BitConverter]::ToUInt32($bi, 12)
  $tail  = New-Object byte[] ($kLen + $iOld)
  [Array]::Copy($bi, (16 + $hvOld), $tail, 0, ($kLen + $iOld))
  $kern  = New-Object byte[] $kLen
  [Array]::Copy($tail, 0, $kern, 0, $kLen)

  $ird = if ($initrdPath) { [System.IO.File]::ReadAllBytes($initrdPath) } else { New-Object byte[] 0 }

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
  $kernSha = (Get-FileHash -InputStream ([IO.MemoryStream]::new($kern)) -Algorithm SHA256).Hash
  Write-Output ("driver    : {0}  {1:N0} B  sha256={2}" -f $tagEfi, $hv.Length, $h)
  Write-Output ("container : {0}  {1:N0} B  sha256={2} (initrd {3:N0} B, kernel sha256={4})" -f $outC, (Get-Item $outC).Length, $hc, $ird.Length, $kernSha)
} finally {
  # 4) restore the shared baseline artifact (only if this invocation took the backup)
  if (-not $haveBackup -and (Test-Path $sharedBak)) { Copy-Item $sharedBak $sharedEfi -Force }
}
