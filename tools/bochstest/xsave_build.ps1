# PRIVATE build for the XSAVE/OSXSAVE + CPUID.0B work (tag xs*).
#
# Own package Sse42HvXs and own OUTPUT_DIRECTORY, so neither the stale shared
# edkenv\edk2\Sse42Hv package nor any other agent's private package
# (Sse42HvB4 is in use by the KD work) is touched.  Sources come from the
# isolated git worktree work\Sse42HvDxe_xsave, never from the shared tree that
# still carries another agent's uncommitted edits.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\xsave_build.ps1 -Tag xs
#   ... -LinuxDropIoApic on -Tag xslin          (Linux rigs need TRUE)
#   ... -VerboseOut -Tag xsdbg                  (guest-mode self-test evidence)
#
# Outputs:
#   bochstest\Sse42HvDxe_<Tag>.efi   the driver (RELEASE)
#   bochstest\lb_<Tag>.bin           container, hv only (kernel_size = 0)
param(
  [string]$Tag = "xs",
  [string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe_xsave",
  [switch]$VerboseOut,
  [ValidateSet("on", "off")][string]$S3 = "on",
  [ValidateSet("on", "off")][string]$LinuxDropIoApic = "off",
  # SSE42HV_POST_EBS_TRACE: bounded post-ExitBootServices handoff trace
  # (diagnostic builds only; the code is compiled out at 0).
  [ValidateSet("0", "1")][string]$DiagPostEbs = "0",
  [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$edk = Join-Path $root "edkenv\edk2"
$nasm = Join-Path $root "tools\nasm-3.02"
$make = "C:\Program Files (x86)\Sysprogs\VisualGDB"
$b = Join-Path $root "bochstest"
$pkgSrc = Join-Path $edk "Sse42Hv"
$pkg = Join-Path $edk "Sse42HvXs"
$efi = Join-Path $edk "Build\Sse42HvXs\RELEASE_CLANGPDB\X64\Sse42HvDxe.efi"
$logTxt = Join-Path $edk "build_xsave.txt"

if (-not $SkipBuild) {
  if (Test-Path $pkg) { Remove-Item -Recurse -Force $pkg }
  Copy-Item $pkgSrc $pkg -Recurse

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

  foreach ($f in @((Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"),
                   (Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.inf"))) {
    $t = [System.IO.File]::ReadAllText($f)
    $t = $t.Replace("Sse42Hv/", "Sse42HvXs/")
    [System.IO.File]::WriteAllText($f, $t)
  }

  $dsc = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
  $txt = [System.IO.File]::ReadAllText($dsc)
  $txt = $txt.Replace("OUTPUT_DIRECTORY               = Build/Sse42Hv",
                      "OUTPUT_DIRECTORY               = Build/Sse42HvXs")
  $v = $(if ($VerboseOut) { "TRUE" } else { "FALSE" })
  $txt = [regex]::Replace($txt, "(PcdSse42HvVerbose\|)(TRUE|FALSE)", "`${1}$v")
  $s = $(if ($S3 -eq "on") { "TRUE" } else { "FALSE" })
  $l = $(if ($LinuxDropIoApic -eq "on") { "TRUE" } else { "FALSE" })
  $txt = [regex]::Replace($txt, "(PcdSse42HvLinuxDropIoApic\|)(TRUE|FALSE)", "`${1}$l")
  [System.IO.File]::WriteAllText($dsc, $txt)
  Write-Output ("private DSC: Verbose={0} S3={1} LinuxDropIoApic={2}" -f $v, $s, $l)

  # Diagnostic macros live in Internal.h; override them in the private copy only.
  $int = Join-Path $pkg "Sse42HvDxe\Internal.h"
  $it = [System.IO.File]::ReadAllText($int)
  $it = [regex]::Replace($it, "(#define\s+SSE42HV_POST_EBS_TRACE\s+)(\d)", "`${1}$DiagPostEbs")
  [System.IO.File]::WriteAllText($int, $it)
  Write-Output ("private Internal.h: SSE42HV_POST_EBS_TRACE={0}" -f $DiagPostEbs)

  $env:WORKSPACE = $edk
  $env:EDK_TOOLS_PATH = Join-Path $edk "BaseTools"
  $env:BASE_TOOLS_PATH = $env:EDK_TOOLS_PATH
  $env:CONF_PATH = Join-Path $edk "Conf"
  $env:PYTHON_COMMAND = "python"
  $env:PYTHONPATH = Join-Path $edk "BaseTools\Source\Python"
  $env:PATH = "$nasm;" + (Join-Path $edk "BaseTools\Bin\Win32") + ";C:\Program Files\LLVM\bin;$make;" +
              (Join-Path $edk "BaseTools\BinWrappers\WindowsLike") + ";" + $env:PATH
  $env:EDK_NO_MP = "1"

  Push-Location $edk
  cmd /c "python -u BaseTools\Source\Python\build\build.py -p Sse42HvXs\Sse42HvDxe\Sse42HvDxe.dsc -a X64 -t CLANGPDB -b RELEASE -n 4 > build_xsave.txt 2>&1"
  $rc = $LASTEXITCODE
  Pop-Location
  if ($rc -ne 0 -or -not (Test-Path $efi)) {
    Write-Output "BUILD FAILED rc=$rc - tail of $logTxt"
    if (Test-Path $logTxt) { Get-Content $logTxt -Tail 40 }
    exit 1
  }
  if ((Get-Content $logTxt -Tail 60 | Select-String -SimpleMatch '- Failed -').Count -gt 0) {
    Write-Output "BUILD FAILED - '- Failed -' in $logTxt"
    Get-Content $logTxt -Tail 40
    exit 1
  }
}

$tagEfi = Join-Path $b "Sse42HvDxe_$Tag.efi"
Copy-Item $efi $tagEfi -Force
$hv = [System.IO.File]::ReadAllBytes($tagEfi)

# container: hv only, kernel_size = 0 so the SelfTest loader starts no OS.
$outC = Join-Path $b "lb_${Tag}.bin"
$fs = [System.IO.File]::Create($outC)
try {
  $fs.Write([System.Text.Encoding]::ASCII.GetBytes("SSE4"), 0, 4)
  $hdr = New-Object byte[] 12
  [Array]::Copy([BitConverter]::GetBytes([UInt32]$hv.Length), 0, $hdr, 0, 4)
  $fs.Write($hdr, 0, 12)
  $fs.Write($hv, 0, $hv.Length)
} finally {
  $fs.Dispose()
}

Write-Output ("driver    : {0}  {1:N0} B  sha256={2}" -f $tagEfi, $hv.Length, (Get-FileHash $tagEfi -Algorithm SHA256).Hash)
Write-Output ("container : {0}  {1:N0} B  sha256={2}" -f $outC, (Get-Item $outC).Length, (Get-FileHash $outC -Algorithm SHA256).Hash)
