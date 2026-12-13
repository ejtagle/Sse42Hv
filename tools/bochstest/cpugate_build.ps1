# PRIVATE build helper for the CPU-gate work (NetBurst widening + runtime
# capability verification).
#
# Builds from the linked worktree work\Sse42HvDxe-cpugate in a PRIVATE
# package copy (edkenv\edk2\Sse42HvC) so it cannot race another agent's
# build (shared Sse42Hv / Sse42HvW / Sse42HvP / Sse42HvWin) and so its
# output goes to Build\Sse42HvC.  The compiler, DSC and flags are exactly
# tools\build_efi.ps1's; only the package directory is private.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\cpugate_build.ps1 -Tag cpugateprod -LinuxDropIoApic off -NoContainer
#   powershell -ExecutionPolicy Bypass -File bochstest\cpugate_build.ps1 -Tag cpugate
#   powershell -ExecutionPolicy Bypass -File bochstest\cpugate_build.ps1 -Tag faultfam -GateFault 1
#
# -GateFault N patches PcdSse42HvCpuGateFault in the private DSC:
#   1 = unsupported family, 2 = missing IA-32e guest, 3 = NMI degrade,
#   4 = unsupported NetBurst model.  0 = production.
#
# The Linux verification rigs need PcdSse42HvLinuxDropIoApic=TRUE (the
# committed default FALSE panics Linux 6.10 at 7.2 s), so that is the
# default here.  -LinuxDropIoApic off reproduces the production artifact.
param(
  [string]$Tag = "cpugate",
  [string]$Target = "RELEASE",
  [ValidateSet(0, 1, 2, 3, 4)][int]$GateFault = 0,
  [ValidateSet("on", "off")][string]$LinuxDropIoApic = "on",
  [ValidateSet("on", "off")][string]$S3Trigger = "off",
  [string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe-cpugate",
  [switch]$NoContainer,
  [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$edk  = Join-Path $root "edkenv\edk2"
$nasm = Join-Path $root "tools\nasm-3.02"
$make = "C:\Program Files (x86)\Sysprogs\VisualGDB"
$b    = Join-Path $root "bochstest"
$pkgSrc = Join-Path $edk "Sse42Hv"
$pkg    = Join-Path $edk "Sse42HvC"
$sw = [Diagnostics.Stopwatch]::StartNew()

if (-not $SkipBuild) {
  # 1) fresh private package copy (read-only source: the shared package)
  if (Test-Path $pkg) { Remove-Item -Recurse -Force $pkg }
  Copy-Item $pkgSrc $pkg -Recurse

  # 2) sync every driver source from the private worktree
  $exts = @("*.c", "*.h", "*.S", "*.asm", "*.inf", "*.dsc", "*.dec")
  $synced = 0
  foreach ($e in $exts) {
    Get-ChildItem (Join-Path $Repo $e) -File | ForEach-Object {
      Copy-Item $_.FullName (Join-Path $pkg "Sse42HvDxe") -Force
      $synced++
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
  Write-Output ("synced {0} driver files from {1}" -f $synced, $Repo)

  # 3) re-root the package references Sse42Hv/ -> Sse42HvC/
  foreach ($f in @((Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"),
                   (Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.inf"))) {
    $t = [System.IO.File]::ReadAllText($f)
    $t = $t.Replace("Sse42Hv/", "Sse42HvC/")
    [System.IO.File]::WriteAllText($f, $t)
  }

  # 4) private output dir + the test PCDs (synced DSC only)
  $dsc = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
  $txt = [System.IO.File]::ReadAllText($dsc)
  $txt = $txt.Replace("OUTPUT_DIRECTORY               = Build/Sse42Hv",
                      "OUTPUT_DIRECTORY               = Build/Sse42HvC")
  $linuxVal = $(if ($LinuxDropIoApic -eq "on") { "TRUE" } else { "FALSE" })
  $txt = [regex]::Replace($txt, "(PcdSse42HvLinuxDropIoApic\|)(TRUE|FALSE)", "`${1}$linuxVal")
  $s3Val = $(if ($S3Trigger -eq "on") { "TRUE" } else { "FALSE" })
  $txt = [regex]::Replace($txt, "(PcdSse42HvTestTriggerS3\|)(TRUE|FALSE)", "`${1}$s3Val")
  $txt2 = [regex]::Replace($txt, "(PcdSse42HvCpuGateFault\|)\d+", "`${1}$GateFault")
  if ($txt2 -eq $txt -and $GateFault -ne 0) { throw "could not patch PcdSse42HvCpuGateFault in $dsc" }
  [System.IO.File]::WriteAllText($dsc, $txt2)
  Write-Output ("private DSC: LinuxDropIoApic={0} TestTriggerS3={1} CpuGateFault={2}" -f $linuxVal, $s3Val, $GateFault)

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
  cmd /c "python -u BaseTools\Source\Python\build\build.py -p Sse42HvC\Sse42HvDxe\Sse42HvDxe.dsc -a X64 -t CLANGPDB -b $Target -n 4 > build_cpugate_$Tag.txt 2>&1"
  $rc = $LASTEXITCODE
  Pop-Location
  $efi = Join-Path $edk "Build\Sse42HvC\${Target}_CLANGPDB\X64\Sse42HvDxe.efi"
  $logTxt = Join-Path $edk "build_cpugate_$Tag.txt"
  $wall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
  if ($rc -ne 0 -or -not (Test-Path $efi)) {
    Write-Output ("BUILD FAILED ($Target) rc=$rc wall=${wall}s - see $logTxt")
    if (Test-Path $logTxt) { Get-Content $logTxt -Tail 40 }
    exit 1
  }
  if ((Get-Content $logTxt -Tail 30 | Select-String -SimpleMatch '- Failed -').Count -gt 0) {
    Write-Output ("BUILD FAILED ($Target) - '- Failed -' in $logTxt")
    Get-Content $logTxt -Tail 30
    exit 1
  }
  Write-Output ("BUILD OK ($Target) rc=$rc wall=${wall}s")
} else {
  $efi = Join-Path $edk "Build\Sse42HvC\${Target}_CLANGPDB\X64\Sse42HvDxe.efi"
}

Copy-Item $efi (Join-Path $b "Sse42HvDxe_$Tag.efi") -Force
$tagEfi = Join-Path $b "Sse42HvDxe_$Tag.efi"
$hv = [System.IO.File]::ReadAllBytes($tagEfi)

if (-not $NoContainer) {
  # repackage the Linux-lifeboat container from lb_z.bin (tail kept byte
  # for byte: same kernel + initrd as the proven rigs).
  $base = Join-Path $b "lb_z.bin"
  $outC = Join-Path $b "lb_$Tag.bin"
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
  Write-Output ("container : {0}  {1:N0} B  sha256={2}" -f $outC, (Get-Item $outC).Length, (Get-FileHash $outC -Algorithm SHA256).Hash)
}

Write-Output ("driver    : {0}  {1:N0} B  sha256={2}" -f $tagEfi, $hv.Length, (Get-FileHash $tagEfi -Algorithm SHA256).Hash)
