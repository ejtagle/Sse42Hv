# PRIVATE build helper for the Sipi cross-page fix + interpreter gating.
#
# Builds from the linked worktree work\Sse42HvDxe-pages in a PRIVATE package
# copy (edkenv\edk2\Sse42HvP) so a parallel agent building the shared
# Sse42Hv / Sse42HvW / Sse42HvA packages cannot race this build and this build
# cannot disturb theirs.  Output goes to Build\Sse42HvP.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\pages_build.ps1 -Tag pages
#   powershell -ExecutionPolicy Bypass -File bochstest\pages_build.ps1 -Tag pagesprod -LinuxDropIoApic off
#   powershell -ExecutionPolicy Bypass -File bochstest\pages_build.ps1 -Tag pages_s3 -S3
#
# The Linux verification rigs need PcdSse42HvLinuxDropIoApic=TRUE (the
# committed default FALSE panics Linux 6.10 at 7.2 s), so that is the default
# here.  -LinuxDropIoApic off reproduces the production artifact.
#
# Snapshots Sse42HvDxe_<Tag>.efi and repackages lb_<Tag>.bin from lb_z.bin
# (kernel+initrd tail kept byte for byte) unless -NoContainer is given.
# -S3 repacks from lb_s3fix3.bin (the S3 test initrd) instead.
param(
  [string]$Tag = "pages",
  [string]$Target = "RELEASE",
  [ValidateSet("on", "off")][string]$S3Trigger = "off",
  [ValidateSet("on", "off")][string]$LinuxDropIoApic = "on",
  [ValidateSet("on", "off")][string]$Vm86 = "on",
  [string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe-pages",
  [switch]$S3,
  [switch]$SkipBuild,
  [switch]$NoContainer
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$edk  = Join-Path $root "edkenv\edk2"
$nasm = Join-Path $root "tools\nasm-3.02"
$make = "C:\Program Files (x86)\Sysprogs\VisualGDB"
$b    = Join-Path $root "bochstest"
$pkgSrc = Join-Path $edk "Sse42Hv"
$pkg    = Join-Path $edk "Sse42HvP"

if (-not $SkipBuild) {
  # 1) fresh private package copy (read-only source: the shared package)
  if (Test-Path $pkg) { Remove-Item -Recurse -Force $pkg }
  Copy-Item $pkgSrc $pkg -Recurse

  # 2) sync the driver sources from the private worktree (all 38 repo files)
  $exts = @("*.c", "*.h", "*.S", "*.asm", "*.inf", "*.dsc", "*.dec")
  $synced = 0
  foreach ($e in $exts) {
    Get-ChildItem (Join-Path $Repo $e) -File | ForEach-Object {
      Copy-Item $_.FullName (Join-Path $pkg "Sse42HvDxe") -Force
      $synced++
    }
  }
  if ($synced -ne 38) { Write-Output "WARNING: synced $synced files, expected 38" }
  #
  # The driver is modular: hw/vmx/, hw/emu/, hw/cpuid/, hw/s3/, hw/guest/,
  # hw/platform/, hw/gfx/ and the AMD-V backend in hw/svm/.  EDK II modules
  # have no subdirectories and the INF lists bare names, so every module
  # tree is staged flat next to the root sources (the rule
  # .github/scripts/build-profiles.ps1 uses).  A tree this checkout does not
  # have is skipped, so a partial tree still builds the modules it has.
  foreach ($moduleDir in @("vmx", "emu", "cpuid", "s3", "guest", "platform", "gfx", "svm")) {
      $moduleSrc = Join-Path (Join-Path $Repo "hw") $moduleDir
      if (Test-Path $moduleSrc) {
          Get-ChildItem $moduleSrc -File | ForEach-Object {
              Copy-Item $_.FullName (Join-Path $pkg "Sse42HvDxe") -Force
          }
      }
  }
  Get-ChildItem (Join-Path $Repo "Sse42HvSerialLib") -File | ForEach-Object {
    Copy-Item $_.FullName (Join-Path $pkg "Sse42HvSerialLib") -Force
  }

  # 3) re-root the package references Sse42Hv/ -> Sse42HvP/
  foreach ($f in @((Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"),
                   (Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.inf"))) {
    $t = [System.IO.File]::ReadAllText($f)
    $t = $t.Replace("Sse42Hv/", "Sse42HvP/")
    [System.IO.File]::WriteAllText($f, $t)
  }

  # 4) private output dir + the test PCDs (synced DSC only)
  $dsc = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
  $txt = [System.IO.File]::ReadAllText($dsc)
  $txt = $txt.Replace("OUTPUT_DIRECTORY               = Build/Sse42Hv",
                      "OUTPUT_DIRECTORY               = Build/Sse42HvP")
  $val = $(if ($S3Trigger -eq "on") { "TRUE" } else { "FALSE" })
  $txt = [regex]::Replace($txt, "(PcdSse42HvTestTriggerS3\|)(TRUE|FALSE)", "`${1}$val")
  $linuxVal = $(if ($LinuxDropIoApic -eq "on") { "TRUE" } else { "FALSE" })
  $txt = [regex]::Replace($txt, "(PcdSse42HvLinuxDropIoApic\|)(TRUE|FALSE)", "`${1}$linuxVal")
  [System.IO.File]::WriteAllText($dsc, $txt)
  Write-Output ("private DSC: PcdSse42HvTestTriggerS3={0} PcdSse42HvLinuxDropIoApic={1}" -f $val, $linuxVal)

  # 4b) the VM86 switch is a compile-time #define in Internal.h, not a PCD.
  $internal = Join-Path $pkg "Sse42HvDxe\Internal.h"
  $it = [System.IO.File]::ReadAllText($internal)
  $vm86Val = $(if ($Vm86 -eq "on") { "1" } else { "0" })
  $it2 = [regex]::Replace($it, "(#define SSE42HV_SIPI_VM86\s+)\d+", "`${1}$vm86Val")
  if ($it2 -eq $it -and $Vm86 -eq "off") { throw "could not patch SSE42HV_SIPI_VM86 in $internal" }
  [System.IO.File]::WriteAllText($internal, $it2)
  Write-Output ("private Internal.h: SSE42HV_SIPI_VM86={0}" -f $vm86Val)

  # 5) environment (same as tools\build_efi.ps1)
  $env:WORKSPACE       = $edk
  $env:EDK_TOOLS_PATH  = Join-Path $edk "BaseTools"
  $env:BASE_TOOLS_PATH = $env:EDK_TOOLS_PATH
  $env:CONF_PATH       = Join-Path $edk "Conf"
  $env:PYTHON_COMMAND  = "python"
  $env:PYTHONPATH      = Join-Path $edk "BaseTools\Source\Python"
  $env:PATH = "$nasm;" + (Join-Path $edk "BaseTools\Bin\Win32") + ";C:\Program Files\LLVM\bin;$make;" +
              (Join-Path $edk "BaseTools\BinWrappers\WindowsLike") + ";" + $env:PATH
  $env:EDK_NO_MP = "1"

  Push-Location $edk
  cmd /c "python -u BaseTools\Source\Python\build\build.py -p Sse42HvP\Sse42HvDxe\Sse42HvDxe.dsc -a X64 -t CLANGPDB -b $Target -n 4 > build_pages_$Target.txt 2>&1"
  $rc = $LASTEXITCODE
  Pop-Location
  $efi = Join-Path $edk "Build\Sse42HvP\${Target}_CLANGPDB\X64\Sse42HvDxe.efi"
  $logTxt = Join-Path $edk "build_pages_$Target.txt"
  if ($rc -ne 0 -or -not (Test-Path $efi)) {
    Write-Output "BUILD FAILED ($Target) rc=$rc - see $logTxt"
    if (Test-Path $logTxt) { Get-Content $logTxt -Tail 40 }
    exit 1
  }
  $tail = Get-Content $logTxt -Tail 30
  if (($tail | Select-String -SimpleMatch '- Failed -').Count -gt 0) {
    Write-Output "BUILD FAILED ($Target) - '- Failed -' in $logTxt"
    Get-Content $logTxt -Tail 30
    exit 1
  }
} else {
  $efi = Join-Path $edk "Build\Sse42HvP\${Target}_CLANGPDB\X64\Sse42HvDxe.efi"
}

Copy-Item $efi (Join-Path $b "Sse42HvDxe_$Tag.efi") -Force
$tagEfi = Join-Path $b "Sse42HvDxe_$Tag.efi"
$hv = [System.IO.File]::ReadAllBytes($tagEfi)

if (-not $NoContainer) {
  # repackage the container from lb_z.bin (normal boot) or lb_s3fix3.bin (S3)
  $base = Join-Path $b $(if ($S3) { "lb_s3fix3.bin" } else { "lb_z.bin" })
  $outC = Join-Path $b $(if ($S3) { "lb_${Tag}_s3.bin" } else { "lb_$Tag.bin" })
  $bi = [System.IO.File]::ReadAllBytes($base)
  $hvOld = [BitConverter]::ToUInt32($bi, 4)
  $kLen  = [BitConverter]::ToUInt32($bi, 8)
  $iLen  = [BitConverter]::ToUInt32($bi, 12)
  $tail  = New-Object byte[] ($kLen + $iLen)
  [Array]::Copy($bi, (16 + $hvOld), $tail, 0, ($kLen + $iLen))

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
  Write-Output ("container : {0}  {1:N0} B  sha256={2}" -f $outC, (Get-Item $outC).Length, $hc)
}

$h = (Get-FileHash $tagEfi -Algorithm SHA256).Hash
Write-Output ("driver    : {0}  {1:N0} B  sha256={2}" -f $tagEfi, $hv.Length, $h)
