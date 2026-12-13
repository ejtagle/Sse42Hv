# PRIVATE Linux-rig build for the blocker-3 round.
#
# The Linux verification rigs need PcdSse42HvLinuxDropIoApic=TRUE (the committed
# default is FALSE, which is Windows-correct and panics Linux).  This builds
# work\Sse42HvDxe (HEAD) into the PRIVATE package edkenv\edk2\Sse42HvW so the
# shared Sse42Hv package and any parallel build are untouched, and repackages
# the two verified containers with only the hypervisor image replaced:
#
#   lb_<Tag>.bin     normal boot   <- kernel+initrd tail of lb_b2wl.bin
#   lb_<Tag>s3.bin   S3 test initrd<- kernel+initrd tail of lb_b2s3.bin
#
#   powershell -ExecutionPolicy Bypass -File bochstest\linux_build_b3.ps1 -Tag b3wl
param(
  [string]$Tag = "b3wl",
  [string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe",
  [string]$NormalBase = "lb_b2wl.bin",
  [string]$S3Base = "lb_b2s3.bin",
  [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$edk = Join-Path $root "edkenv\edk2"
$nasm = Join-Path $root "tools\nasm-3.02"
$make = "C:\Program Files (x86)\Sysprogs\VisualGDB"
$b = Join-Path $root "bochstest"
$pkgSrc = Join-Path $edk "Sse42Hv"
$pkg = Join-Path $edk "Sse42HvW"
$efi = Join-Path $edk "Build\Sse42HvW\RELEASE_CLANGPDB\X64\Sse42HvDxe.efi"

if (-not $SkipBuild) {
  if (Test-Path $pkg) { Remove-Item -Recurse -Force $pkg }
  Copy-Item $pkgSrc $pkg -Recurse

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

  foreach ($f in @((Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"),
                   (Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.inf"))) {
    $t = [System.IO.File]::ReadAllText($f)
    $t = $t.Replace("Sse42Hv/", "Sse42HvW/")
    [System.IO.File]::WriteAllText($f, $t)
  }

  $dsc = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
  $txt = [System.IO.File]::ReadAllText($dsc)
  $txt = $txt.Replace("OUTPUT_DIRECTORY               = Build/Sse42Hv",
                      "OUTPUT_DIRECTORY               = Build/Sse42HvW")
  $txt = [regex]::Replace($txt, "(PcdSse42HvTestTriggerS3\|)(TRUE|FALSE)", '${1}FALSE')
  $txt = [regex]::Replace($txt, "(PcdSse42HvLinuxDropIoApic\|)(TRUE|FALSE)", '${1}TRUE')
  $txt = [regex]::Replace($txt, "(PcdSse42HvForceX2ApicPlatform\|)(TRUE|FALSE)", '${1}FALSE')
  $txt = [regex]::Replace($txt, "(PcdSse42HvKvmCompat\|)(TRUE|FALSE)", '${1}FALSE')
  $txt = [regex]::Replace($txt, "(PcdSse42HvCpuGateFault\|)(0|1)", '${1}0')
  [System.IO.File]::WriteAllText($dsc, $txt)
  Write-Output "private DSC (Sse42HvW): LinuxDropIoApic=TRUE TestTriggerS3=FALSE ForceX2Apic=FALSE KvmCompat=FALSE CpuGateFault=0"

  $env:WORKSPACE = $edk
  $env:EDK_TOOLS_PATH = Join-Path $edk "BaseTools"
  $env:BASE_TOOLS_PATH = $env:EDK_TOOLS_PATH
  $env:CONF_PATH = Join-Path $edk "Conf"
  $env:PYTHON_COMMAND = "python"
  $env:PYTHONPATH = Join-Path $edk "BaseTools\Source\Python"
  $env:PATH = "$nasm;" + (Join-Path $edk "BaseTools\Bin\Win32") + ";C:\Program Files\LLVM\bin;$make;" +
              (Join-Path $edk "BaseTools\BinWrappers\WindowsLike") + ";" + $env:PATH
  $env:EDK_NO_MP = "1"

  $logTxt = Join-Path $edk "build_linux_b3.txt"
  Push-Location $edk
  cmd /c "python -u BaseTools\Source\Python\build\build.py -p Sse42HvW\Sse42HvDxe\Sse42HvDxe.dsc -a X64 -t CLANGPDB -b RELEASE -n 4 > build_linux_b3.txt 2>&1"
  $rc = $LASTEXITCODE
  Pop-Location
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

function Make-Container([string]$Base, [string]$Out) {
  $bi = [System.IO.File]::ReadAllBytes((Join-Path $b $Base))
  $kLen = [BitConverter]::ToUInt32($bi, 8)
  $iLen = [BitConverter]::ToUInt32($bi, 12)
  $hvOld = [BitConverter]::ToUInt32($bi, 4)
  $tail = New-Object byte[] ($kLen + $iLen)
  [Array]::Copy($bi, (16 + $hvOld), $tail, 0, ($kLen + $iLen))
  $outC = Join-Path $b $Out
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
  Write-Output ("  {0,-16} from {1,-14} kernel={2} initrd={3}  sha256={4}" -f `
    $Out, $Base, $kLen, $iLen, (Get-FileHash $outC -Algorithm SHA256).Hash)
}

Write-Output ("driver : {0}  {1:N0} B  sha256={2}" -f $tagEfi, $hv.Length, (Get-FileHash $tagEfi -Algorithm SHA256).Hash)
Make-Container $NormalBase "lb_$Tag.bin"
Make-Container $S3Base "lb_${Tag}s3.bin"
