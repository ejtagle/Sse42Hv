# PRIVATE build helper for the Windows-critical audit fixes (winfix).
#
# Builds from the linked worktree work\Sse42HvDxe-winfix in a PRIVATE package
# copy (edkenv\edk2\Sse42HvW) so that a parallel agent building the shared
# Sse42Hv package cannot race this build and this build cannot disturb it.
# The compiler, DSC and flags are exactly tools\build_efi.ps1's; only the
# package directory is private.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\winfix_build.ps1 -Tag winfix5
#   powershell -ExecutionPolicy Bypass -File bochstest\winfix_build.ps1 -Tag winfix5s3 -S3Trigger on
#
# Snapshots Sse42HvDxe_<Tag>.efi and repackages lb_<Tag>.bin from lb_z.bin
# (kernel+initrd tail kept byte for byte).
param(
  [string]$Tag = "winfix",
  [string]$Target = "RELEASE",
  [ValidateSet("on", "off")][string]$S3Trigger = "off",
  [ValidateSet("on", "off")][string]$LinuxDropIoApic = "on",
  [switch]$ForceHltPark,
  [string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe-winfix",
  [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$edk  = Join-Path $root "edkenv\edk2"
$nasm = Join-Path $root "tools\nasm-3.02"
$make = "C:\Program Files (x86)\Sysprogs\VisualGDB"
$b    = Join-Path $root "bochstest"
$pkgSrc = Join-Path $edk "Sse42Hv"
$pkg    = Join-Path $edk "Sse42HvW"

if (-not $SkipBuild) {
  # 1) fresh private package copy (read-only source: the shared package)
  if (Test-Path $pkg) { Remove-Item -Recurse -Force $pkg }
  Copy-Item $pkgSrc $pkg -Recurse

  # 2) sync the driver sources from the private worktree
  $exts = @("*.c", "*.h", "*.S", "*.asm", "*.inf", "*.dsc", "*.dec")
  foreach ($e in $exts) {
    Get-ChildItem (Join-Path $Repo $e) -File | ForEach-Object {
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

  # 3) re-root the package references Sse42Hv/ -> Sse42HvW/
  foreach ($f in @((Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"),
                   (Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.inf"))) {
    $t = [System.IO.File]::ReadAllText($f)
    $t = $t.Replace("Sse42Hv/", "Sse42HvW/")
    [System.IO.File]::WriteAllText($f, $t)
  }

  # 4) private output dir + the S3 test-trigger PCD (synced DSC only)
  #
  # -ForceHltPark is a LOCAL test-only build (never committed, never a PCD):
  # it forces VmxMiscWaitForSipiSupported = FALSE in the synced copy so the
  # Wolfdale HLT-park fallback runs on Bochs rigs, which advertise bit 8 = 1.
  #
  if ($ForceHltPark) {
    $vh = Join-Path $pkg "Sse42HvDxe\VmxHost.c"
    $t = [System.IO.File]::ReadAllText($vh)
    $pat = "gVmxHostBlock\.VmxMiscWaitForSipiSupported\s*=\s*\r?\n\s*gVmxHostBlock\.VmxMiscWaitForSipiHw;"
    if ([regex]::Matches($t, $pat).Count -eq 0) {
      Write-Output "ForceHltPark: pattern not found - refusing"
      exit 1
    }
    $t = [regex]::Replace($t, $pat, "gVmxHostBlock.VmxMiscWaitForSipiSupported = FALSE;")
    [System.IO.File]::WriteAllText($vh, $t)
    Write-Output "private VmxHost.c: VmxMiscWaitForSipiSupported forced FALSE (HLT park test)"
  }
  $dsc = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
  $txt = [System.IO.File]::ReadAllText($dsc)
  $txt = $txt.Replace("OUTPUT_DIRECTORY               = Build/Sse42Hv",
                      "OUTPUT_DIRECTORY               = Build/Sse42HvW")
  $val = $(if ($S3Trigger -eq "on") { "TRUE" } else { "FALSE" })
  $txt = [regex]::Replace($txt, "(PcdSse42HvTestTriggerS3\|)(TRUE|FALSE)", "`${1}$val")
  $linuxVal = $(if ($LinuxDropIoApic -eq "on") { "TRUE" } else { "FALSE" })
  $txt = [regex]::Replace($txt, "(PcdSse42HvLinuxDropIoApic\|)(TRUE|FALSE)", "`${1}$linuxVal")
  [System.IO.File]::WriteAllText($dsc, $txt)
  Write-Output ("private DSC: PcdSse42HvTestTriggerS3={0} PcdSse42HvLinuxDropIoApic={1}" -f $val, $linuxVal)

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

  if (-not $SkipBuild) {
    Push-Location $edk
    cmd /c "python -u BaseTools\Source\Python\build\build.py -p Sse42HvW\Sse42HvDxe\Sse42HvDxe.dsc -a X64 -t CLANGPDB -b $Target -n 4 > build_winfix_$Target.txt 2>&1"
    $rc = $LASTEXITCODE
    Pop-Location
    $efi = Join-Path $edk "Build\Sse42HvW\${Target}_CLANGPDB\X64\Sse42HvDxe.efi"
    $logTxt = Join-Path $edk "build_winfix_$Target.txt"
    if ($rc -ne 0 -or -not (Test-Path $efi)) {
      Write-Output "BUILD FAILED ($Target) rc=$rc - see $logTxt"
      if (Test-Path $logTxt) { Get-Content $logTxt -Tail 20 }
      exit 1
    }
    if (Test-Path $logTxt) {
      $tail = Get-Content $logTxt -Tail 30
      if (($tail | Select-String -SimpleMatch '- Failed -').Count -gt 0) {
        Write-Output "BUILD FAILED ($Target) - '- Failed -' in $logTxt"
        Get-Content $logTxt -Tail 20
        exit 1
      }
    }
  } else {
    $efi = Join-Path $edk "Build\Sse42HvW\${Target}_CLANGPDB\X64\Sse42HvDxe.efi"
  }
} else {
  $efi = Join-Path $edk "Build\Sse42HvW\${Target}_CLANGPDB\X64\Sse42HvDxe.efi"
}

Copy-Item $efi (Join-Path $b "Sse42HvDxe_$Tag.efi") -Force
$tagEfi = Join-Path $b "Sse42HvDxe_$Tag.efi"
$hv = [System.IO.File]::ReadAllBytes($tagEfi)

# repackage the container from lb_z.bin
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
