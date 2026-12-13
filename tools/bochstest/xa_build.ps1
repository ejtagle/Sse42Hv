# PRIVATE build helper for the Clover x2APIC / KVM-compat work (run_xa.ps1).
#
# Syncs the repo driver sources into the EDK2 package tree, overrides the three
# new feature PCDs in the SYNCED DSC only (the repo DSC keeps the production
# values), builds RELEASE, saves bochstest\Sse42HvDxe_<Tag>.efi and repackages
# bochstest\lb_<Tag>.bin from lb_z.bin (kernel tail byte-for-byte).
#
#   powershell -ExecutionPolicy Bypass -File bochstest\xa_build.ps1 -Tag xa0 `
#     -X2ApicForce on -ApicTrace on -Kvm off
#
# The repo working tree is NOT modified.  The shared out\Sse42HvDxe_RELEASE.efi
# is snapshotted first and restored afterwards, so a private build never leaves
# a private artifact where the shared rig looks.
param(
  [string]$Tag = "xa0",
  [string]$Target = "RELEASE",
  [ValidateSet("on", "off")][string]$X2ApicForce = "off",
  [ValidateSet("on", "off")][string]$ApicTrace = "off",
  [ValidateSet("on", "off")][string]$Kvm = "off",
  [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$repo = Join-Path $root "work\Sse42HvDxe"
$pkg  = Join-Path $root "edkenv\edk2\Sse42Hv"
$b    = Join-Path $root "bochstest"

$sharedEfi = Join-Path $root "out\Sse42HvDxe_$Target.efi"
$sharedBak = Join-Path $b "Sse42HvDxe_shared_backup_xa.efi"
$haveBackup = Test-Path $sharedBak
if (-not $haveBackup -and (Test-Path $sharedEfi)) { Copy-Item $sharedEfi $sharedBak -Force }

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

# 2) PCD overrides in the SYNCED DSC only
$dscPath = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
$txt = [System.IO.File]::ReadAllText($dscPath)
$switches = @(
  @{ Name = "PcdSse42HvForceX2ApicPlatform"; Value = $(if ($X2ApicForce -eq "on") { "TRUE" } else { "FALSE" }) },
  @{ Name = "PcdSse42HvApicTrace";           Value = $(if ($ApicTrace   -eq "on") { "TRUE" } else { "FALSE" }) },
  @{ Name = "PcdSse42HvKvmCompat";           Value = $(if ($Kvm         -eq "on") { "TRUE" } else { "FALSE" }) }
)
$summary = @()
foreach ($sw in $switches) {
  $needle = "gSse42HvTokenSpaceGuid." + $sw.Name + "|FALSE"
  $repl   = "gSse42HvTokenSpaceGuid." + $sw.Name + "|" + $sw.Value
  if ($txt -notmatch [regex]::Escape($needle)) {
    if ($txt -match [regex]::Escape("gSse42HvTokenSpaceGuid." + $sw.Name + "|TRUE")) {
      $txt = $txt.Replace("gSse42HvTokenSpaceGuid." + $sw.Name + "|TRUE", $repl)
      $summary += ("{0}={1}" -f $sw.Name, $sw.Value)
      continue
    }
    throw "synced DSC: $($sw.Name) line not found"
  }
  $txt = $txt.Replace($needle, $repl)
  $summary += ("{0}={1}" -f $sw.Name, $sw.Value)
}
[System.IO.File]::WriteAllText($dscPath, $txt)
Write-Output ("synced DSC overrides: " + ($summary -join ", "))

try {
  # 3) build (or reuse a private EFI copy for a repack only)
  if ($SkipBuild) {
    $efi = Join-Path $b "Sse42HvDxe_$Tag.efi"
    if (-not (Test-Path $efi)) { throw "SkipBuild: $efi does not exist" }
  } else {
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
    Copy-Item $efi (Join-Path $b "Sse42HvDxe_$Tag.efi") -Force
  }
  $tagEfi = Join-Path $b "Sse42HvDxe_$Tag.efi"
  $hv = [System.IO.File]::ReadAllBytes($tagEfi)

  # 4) repackage the container from lb_z.bin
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

  $h  = (Get-FileHash $tagEfi -Algorithm SHA256).Hash
  $hc = (Get-FileHash $outC -Algorithm SHA256).Hash
  Write-Output ("driver    : {0}  {1:N0} B  sha256={2}" -f $tagEfi, $hv.Length, $h)
  Write-Output ("container : {0}  {1:N0} B  sha256={2}" -f $outC, (Get-Item $outC).Length, $hc)
} finally {
  # 5) restore the shared baseline artifact (only if this invocation took the backup)
  if (-not $haveBackup -and (Test-Path $sharedBak)) { Copy-Item $sharedBak $sharedEfi -Force }
}
