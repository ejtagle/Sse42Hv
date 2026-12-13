# PRIVATE build for the WinPE (Windows 11 25H2) rig - b5 (SIPI sender-launch switch)
# Own package Sse42HvB5, so the stale shared
# edkenv\edk2\Sse42Hv package and any other agent's build are untouched.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\wpe_build_b4.ps1 -Tag b6 -DiagPostEbs 1 -DiagSipi 0
#   powershell -ExecutionPolicy Bypass -File bochstest\wpe_build_b5.ps1 -Tag b6
#   ... -LinuxDropIoApic on ...   (only the Linux rigs need that)
#
# Outputs:
#   bochstest\Sse42HvDxe_<Tag>.efi   the driver (RELEASE)
#   bochstest\lb_<Tag>.bin           container, hv only (kernel_size = 0)
param(
  [string]$Tag = "b3",
  [string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe",
  [switch]$VerboseOut,
  [ValidateSet("on", "off")][string]$S3 = "on",
  [ValidateSet("on", "off")][string]$LinuxDropIoApic = "off",
  # SSE42HV_WINPE_THUNK_SRC: dump the source of the thunk's RCX (rig-specific).
  [ValidateSet("0", "1")][string]$DiagSrc = "0",
  # SSE42HV_ILLUSION_GP_TRACE: intercept the first #GP inside the illusion so a
  # wild branch leaves a record instead of a 100+ MB Bochs interrupt() loop.
  [ValidateSet("0", "1")][string]$DiagGp = "0",
  # SSE42HV_POST_EBS_TRACE: bounded post-ExitBootServices handoff trace.
  [ValidateSet("0", "1")][string]$DiagPostEbs = "0",
  # SSE42HV_SIPI_SENDER_LAUNCH: 0 = forward SIPIs instead of the sender-side launch.
  [ValidateSet("0", "1")][string]$DiagSipi = "1",
  [string]$BaseContainer = "",
  [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$edk = Join-Path $root "edkenv\edk2"
$nasm = Join-Path $root "tools\nasm-3.02"
$make = "C:\Program Files (x86)\Sysprogs\VisualGDB"
$b = Join-Path $root "bochstest"
$pkgSrc = Join-Path $edk "Sse42Hv"
$pkg = Join-Path $edk "Sse42HvB5"
$efi = Join-Path $edk "Build\Sse42HvB5\RELEASE_CLANGPDB\X64\Sse42HvDxe.efi"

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
    $t = $t.Replace("Sse42Hv/", "Sse42HvB5/")
    [System.IO.File]::WriteAllText($f, $t)
  }

  $dsc = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
  $txt = [System.IO.File]::ReadAllText($dsc)
  $txt = $txt.Replace("OUTPUT_DIRECTORY               = Build/Sse42Hv",
                      "OUTPUT_DIRECTORY               = Build/Sse42HvB5")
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
  $it = [regex]::Replace($it, "(#define\s+SSE42HV_WINPE_THUNK_SRC\s+)(\d)", "`${1}$DiagSrc")
  $it = [regex]::Replace($it, "(#define\s+SSE42HV_ILLUSION_GP_TRACE\s+)(\d)", "`${1}$DiagGp")
  $it = [regex]::Replace($it, "(#define\s+SSE42HV_POST_EBS_TRACE\s+)(\d)", "`${1}$DiagPostEbs")
  $it = [regex]::Replace($it, "(#define\s+SSE42HV_SIPI_SENDER_LAUNCH\s+)(\d)", "`${1}$DiagSipi")
  [System.IO.File]::WriteAllText($int, $it)
  Write-Output ("private Internal.h: SSE42HV_WINPE_THUNK_SRC={0} SSE42HV_ILLUSION_GP_TRACE={1} SSE42HV_POST_EBS_TRACE={2} SSE42HV_SIPI_SENDER_LAUNCH={3}" -f $DiagSrc, $DiagGp, $DiagPostEbs, $DiagSipi)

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
  cmd /c "python -u BaseTools\Source\Python\build\build.py -p Sse42HvB5\Sse42HvDxe\Sse42HvDxe.dsc -a X64 -t CLANGPDB -b RELEASE -n 4 > build_winpe_b5.txt 2>&1"
  $rc = $LASTEXITCODE
  Pop-Location
  $logTxt = Join-Path $edk "build_winpe_b3.txt"
  if ($rc -ne 0 -or -not (Test-Path $efi)) {
    Write-Output "BUILD FAILED rc=$rc - tail of $logTxt"
    if (Test-Path $logTxt) { Get-Content $logTxt -Tail 30 }
    exit 1
  }
  if ((Get-Content $logTxt -Tail 40 | Select-String -SimpleMatch '- Failed -').Count -gt 0) {
    Write-Output "BUILD FAILED - '- Failed -' in $logTxt"
    Get-Content $logTxt -Tail 30
    exit 1
  }
}

$tagEfi = Join-Path $b "Sse42HvDxe_$Tag.efi"
Copy-Item $efi $tagEfi -Force
$hv = [System.IO.File]::ReadAllBytes($tagEfi)

# container: hv only, kernel_size = 0 so the SelfTest loader starts no OS.
$outC = Join-Path $b "lb_${Tag}.bin"
$tail = [byte[]]@()
$kLen = 0
$iLen = 0
if ($BaseContainer -ne "") {
  $bi = [System.IO.File]::ReadAllBytes((Join-Path $b $BaseContainer))
  $kLen = [BitConverter]::ToUInt32($bi, 8)
  $iLen = [BitConverter]::ToUInt32($bi, 12)
  $hvOld = [BitConverter]::ToUInt32($bi, 4)
  $tail = New-Object byte[] ($kLen + $iLen)
  [Array]::Copy($bi, (16 + $hvOld), $tail, 0, ($kLen + $iLen))
  Write-Output ("base container {0}: keeping kernel={1} initrd={2} bytes" -f $BaseContainer, $kLen, $iLen)
}
$fs = [System.IO.File]::Create($outC)
try {
  $fs.Write([System.Text.Encoding]::ASCII.GetBytes("SSE4"), 0, 4)
  $hdr = New-Object byte[] 12
  [Array]::Copy([BitConverter]::GetBytes([UInt32]$hv.Length), 0, $hdr, 0, 4)
  [Array]::Copy([BitConverter]::GetBytes([UInt32]$kLen), 0, $hdr, 4, 4)
  [Array]::Copy([BitConverter]::GetBytes([UInt32]$iLen), 0, $hdr, 8, 4)
  $fs.Write($hdr, 0, 12)
  $fs.Write($hv, 0, $hv.Length)
  if ($tail.Length -ne 0) { $fs.Write($tail, 0, $tail.Length) }
} finally { $fs.Dispose() }

Write-Output ("driver    : {0}  {1:N0} B  sha256={2}" -f $tagEfi, $hv.Length, (Get-FileHash $tagEfi -Algorithm SHA256).Hash)
Write-Output ("container : {0}  {1:N0} B  sha256={2}" -f $outC, (Get-Item $outC).Length, (Get-FileHash $outC -Algorithm SHA256).Hash)
