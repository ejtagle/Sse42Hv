# PRIVATE build helper for the v18 audit remediation.
#
# Syncs work\Sse42HvDxe -> edkenv\edk2\Sse42Hv\Sse42HvDxe, builds RELEASE,
# snapshots bochstest\Sse42HvDxe_<Tag>.efi and repackages bochstest\lb_<Tag>.bin
# from lb_z.bin (kernel+initrd tail kept byte for byte).
#
#   powershell -ExecutionPolicy Bypass -File bochstest\v18_build.ps1 -Tag v18a
#   powershell -ExecutionPolicy Bypass -File bochstest\v18_build.ps1 -Tag v18s3 -S3Trigger on
#
# -S3Trigger flips PcdSse42HvTestTriggerS3 in the SYNCED DSC only (never the
# repo DSC) so the driver triggers a real S3 suspend from a timer notify; that
# build is what proves the PI S3 cycle.
#
# The shared out\Sse42HvDxe_RELEASE.efi is snapshotted once and restored after,
# so a private build never leaves a private artifact where a shared rig looks.
param(
  [string]$Tag = "v18",
  [string]$Target = "RELEASE",
  [ValidateSet("on", "off")][string]$S3Trigger = "off",
  [string]$Repo = "",
  [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
if ($Repo -eq "") { $Repo = Join-Path $root "work\Sse42HvDxe" }
$repo = $Repo
$pkg  = Join-Path $root "edkenv\edk2\Sse42Hv"
$b    = Join-Path $root "bochstest"

$sharedEfi = Join-Path $root "out\Sse42HvDxe_$Target.efi"
$sharedBak = Join-Path $b "Sse42HvDxe_shared_backup_v18.efi"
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
$val = $(if ($S3Trigger -eq "on") { "TRUE" } else { "FALSE" })
$needle = "gSse42HvTokenSpaceGuid.PcdSse42HvTestTriggerS3|"
$idx = $txt.IndexOf($needle)
if ($idx -lt 0) { throw "synced DSC: PcdSse42HvTestTriggerS3 line not found" }
$lineEnd = $txt.IndexOf("`n", $idx)
$line = $txt.Substring($idx, $lineEnd - $idx)
$newLine = $needle + $val
if ($line.TrimEnd() -ne $newLine) { $txt = $txt.Replace($line, $newLine) }
[System.IO.File]::WriteAllText($dscPath, $txt)
Write-Output ("synced DSC: PcdSse42HvTestTriggerS3={0}" -f $val)

try {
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

  # 3) repackage the container from lb_z.bin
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
  if (-not $haveBackup -and (Test-Path $sharedBak)) { Copy-Item $sharedBak $sharedEfi -Force }
}

