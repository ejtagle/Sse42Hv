# PRIVATE build helper for the v28 three-branch merge and the Phase-2 A/B.
#
# Builds from the MAIN repo worktree (work\Sse42HvDxe) in a PRIVATE package copy
# (edkenv\edk2\Sse42HvMerge) so the drifting shared Sse42Hv package and any other
# agent's build are untouched.  Compiler, DSC and flags are exactly
# tools\build_efi.ps1's; only the package directory (and output dir) is private.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\merge_build.ps1 -Tag m1prod
#   ... -Tag abon -LinuxDropIoApic on            # A/B arm: PCD TRUE, ForceX2Apic FALSE
#   ... -Tag x2 -ForceX2Apic on -LinuxDropIoApic on
#
# Committed defaults are ForceX2Apic=FALSE, LinuxDropIoApic=FALSE.  The script
# prints (and records beside the EFI) the exact PCD values it compiled, so no
# run is ever attributed to the wrong package/profile.
param(
  [string]$Tag = "m1",
  [string]$Target = "RELEASE",
  [ValidateSet("on", "off")][string]$LinuxDropIoApic = "off",
  [ValidateSet("on", "off")][string]$ForceX2Apic = "off",
  [ValidateSet("0", "1")][string]$DiagPostEbs = "0",
  [string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe",
  [string]$Package = "Sse42HvMerge"
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$edk  = Join-Path $root "edkenv\edk2"
$nasm = Join-Path $root "tools\nasm-3.02"
$make = "C:\Program Files (x86)\Sysprogs\VisualGDB"
$b    = Join-Path $root "bochstest"
$pkgSrc = Join-Path $edk "Sse42Hv"
$pkg    = Join-Path $edk $Package

# 0) never build while a rig is running
$busy = @(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'" -ErrorAction SilentlyContinue)
if ($busy.Count -gt 0) {
  $busy | ForEach-Object { Write-Output ("BUSY bochs pid={0}" -f $_.ProcessId) }
  throw "refusing to build while a rig is running"
}

# 1) fresh private package copy (read-only source: the shared package)
if (Test-Path $pkg) { Remove-Item -Recurse -Force $pkg }
Copy-Item $pkgSrc $pkg -Recurse

# 2) sync every driver source from the repo worktree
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
Write-Output ("synced {0} root source files from {1}" -f $synced, $Repo)

# 2b) diagnostic macros live in Internal.h; override them in the private copy only
$int = Join-Path $pkg "Sse42HvDxe\Internal.h"
$it = [System.IO.File]::ReadAllText($int)
$it = [regex]::Replace($it, "(#define\s+SSE42HV_POST_EBS_TRACE\s+)(\d)", "`${1}$DiagPostEbs")
[System.IO.File]::WriteAllText($int, $it)

# 3) re-root the package references Sse42Hv/ -> <Package>/
foreach ($f in @((Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"),
                 (Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.inf"))) {
  $t = [System.IO.File]::ReadAllText($f)
  $t = $t.Replace("Sse42Hv/", "$Package/")
  [System.IO.File]::WriteAllText($f, $t)
}

# 4) private output dir + the PCDs under test (synced DSC only)
$dsc = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
$txt = [System.IO.File]::ReadAllText($dsc)
$txt = [regex]::Replace($txt, "(OUTPUT_DIRECTORY\s*=\s*Build/)" + [regex]::Escape($Package),
                        "`${1}$Package")
$txt = $txt.Replace("OUTPUT_DIRECTORY               = Build/Sse42Hv",
                    "OUTPUT_DIRECTORY               = Build/$Package")
$forceVal = $(if ($ForceX2Apic -eq "on") { "TRUE" } else { "FALSE" })
$linuxVal = $(if ($LinuxDropIoApic -eq "on") { "TRUE" } else { "FALSE" })
$txt = [regex]::Replace($txt, "(PcdSse42HvLinuxDropIoApic\|)(TRUE|FALSE)", "`${1}$linuxVal")
$txt = [regex]::Replace($txt, "(PcdSse42HvForceX2ApicPlatform\|)(TRUE|FALSE)", "`${1}$forceVal")
$txt = [regex]::Replace($txt, "(PcdSse42HvTestTriggerS3\|)(TRUE|FALSE)", '${1}FALSE')
$txt = [regex]::Replace($txt, "(PcdSse42HvKvmCompat\|)(TRUE|FALSE)", '${1}FALSE')
$txt = [regex]::Replace($txt, "(PcdSse42HvCpuGateFault\|)(0|1)", '${1}0')
[System.IO.File]::WriteAllText($dsc, $txt)
$pcdLine = "PCDs: ForceX2Apic=$forceVal LinuxDropIoApic=$linuxVal TestTriggerS3=FALSE KvmCompat=FALSE CpuGateFault=0"
Write-Output ("private DSC ({0}): {1}" -f $Package, $pcdLine)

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

# 6) build
$logTxt = Join-Path $edk "build_${Package}_${Target}_$Tag.txt"
Push-Location $edk
cmd /c "python -u BaseTools\Source\Python\build\build.py -p $Package\Sse42HvDxe\Sse42HvDxe.dsc -a X64 -t CLANGPDB -b $Target -n 4 > `"$logTxt`" 2>&1"
$rc = $LASTEXITCODE
Pop-Location
$efi = Join-Path $edk "Build\$Package\${Target}_CLANGPDB\X64\Sse42HvDxe.efi"
if ($rc -ne 0 -or -not (Test-Path $efi)) {
  Write-Output "BUILD FAILED ($Target) rc=$rc - see $logTxt"
  if (Test-Path $logTxt) { Get-Content $logTxt -Tail 30 }
  exit 1
}
if (Test-Path $logTxt) {
  $tail = Get-Content $logTxt -Tail 40
  if (($tail | Select-String -SimpleMatch '- Failed -').Count -gt 0) {
    Write-Output "BUILD FAILED ($Target) - '- Failed -' in $logTxt"
    Get-Content $logTxt -Tail 30
    exit 1
  }
}

Copy-Item $efi (Join-Path $b "Sse42HvDxe_$Tag.efi") -Force
$tagEfi = Join-Path $b "Sse42HvDxe_$Tag.efi"
$h = (Get-FileHash $tagEfi -Algorithm SHA256).Hash
@(
  "tag          = $Tag",
  "repo         = $Repo",
  "repo_head    = $(git -C $Repo rev-parse HEAD)",
  "package      = $Package",
  "target       = $Target",
  "efi          = Sse42HvDxe_$Tag.efi",
  "efi_bytes    = $((Get-Item $tagEfi).Length)",
  "efi_sha256   = $h",
  "ForceX2Apic  = $forceVal",
  "LinuxDropIoApic = $linuxVal",
  "TestTriggerS3 = FALSE",
  "KvmCompat    = FALSE",
  "CpuGateFault = 0",
  "build_log    = $logTxt"
) | Set-Content (Join-Path $b "Sse42HvDxe_$Tag.pcd.txt")
Write-Output ("driver    : {0}  {1:N0} B  sha256={2}" -f $tagEfi, (Get-Item $tagEfi).Length, $h)
Write-Output ("pcd record: bochstest\Sse42HvDxe_$Tag.pcd.txt  ({0})" -f $pcdLine)
