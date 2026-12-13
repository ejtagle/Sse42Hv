# PRIVATE build helper for the Windows 0x5C / IOMMU work.
#
# Builds from the MAIN repo worktree (work\Sse42HvDxe) in a PRIVATE package copy
# (edkenv\edk2\Sse42HvIommu), so the shared Sse42Hv package and any other
# agent's package/build are untouched.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\iommu_build.ps1 -Tag iommuprod
#   ... -Tag iommuwin  -ForceX2Apic off -LinuxDropIoApic off   (default profile: xAPIC)
#   ... -Tag iommuLin  -ForceX2Apic on  -LinuxDropIoApic on    (Linux rigs)
param(
  [string]$Tag = "iommu",
  [string]$Target = "RELEASE",
  [ValidateSet("on", "off")][string]$ForceX2Apic = "off",
  [ValidateSet("on", "off")][string]$LinuxDropIoApic = "off",
  [string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe"
)

$ErrorActionPreference = "Stop"
$root  = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$edk   = Join-Path $root "edkenv\edk2"
$nasm  = Join-Path $root "tools\nasm-3.02"
$make  = "C:\Program Files (x86)\Sysprogs\VisualGDB"
$b     = Join-Path $root "bochstest"
$pkgSrc = Join-Path $edk "Sse42Hv"
$pkg    = Join-Path $edk "Sse42HvIommu"

# Refuse to build while a rig is running (the rig timing is the measurement).
$busy = @(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'")
if ($busy.Count -gt 0) {
  $busy | ForEach-Object { Write-Host ("BUSY bochs pid={0} cmd={1}" -f $_.ProcessId, $_.CommandLine) }
  throw "refusing to build: a rig is already running"
}

# 1) fresh private package copy (read-only source: the shared package)
if (Test-Path $pkg) { Remove-Item -Recurse -Force $pkg }
Copy-Item $pkgSrc $pkg -Recurse

# 2) sync the driver sources from the repo worktree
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
Write-Output "synced $synced root source files from $Repo"

# 3) re-root the package references Sse42Hv/ -> Sse42HvIommu/
foreach ($f in @((Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"),
                 (Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.inf"))) {
  $t = [System.IO.File]::ReadAllText($f)
  $t = $t.Replace("Sse42Hv/", "Sse42HvIommu/")
  [System.IO.File]::WriteAllText($f, $t)
}

# 4) private output dir + the platform-profile PCDs (synced DSC only)
$dsc = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
$txt = [System.IO.File]::ReadAllText($dsc)
$txt = $txt.Replace("OUTPUT_DIRECTORY               = Build/Sse42Hv",
                    "OUTPUT_DIRECTORY               = Build/Sse42HvIommu")
$x2Val   = $(if ($ForceX2Apic -eq "on") { "TRUE" } else { "FALSE" })
$dropVal = $(if ($LinuxDropIoApic -eq "on") { "TRUE" } else { "FALSE" })
$txt = [regex]::Replace($txt, "(PcdSse42HvForceX2ApicPlatform\|)(TRUE|FALSE)", "`${1}$x2Val")
$txt = [regex]::Replace($txt, "(PcdSse42HvLinuxDropIoApic\|)(TRUE|FALSE)", "`${1}$dropVal")
$txt = [regex]::Replace($txt, "(PcdSse42HvTestTriggerS3\|)(TRUE|FALSE)", '${1}FALSE')
$txt = [regex]::Replace($txt, "(PcdSse42HvKvmCompat\|)(TRUE|FALSE)", '${1}FALSE')
$txt = [regex]::Replace($txt, "(PcdSse42HvCpuGateFault\|)(0|1)", '${1}0')
[System.IO.File]::WriteAllText($dsc, $txt)
Write-Output ("private DSC: ForceX2Apic={0} LinuxDropIoApic={1} TestTriggerS3=FALSE KvmCompat=FALSE CpuGateFault=0" -f $x2Val, $dropVal)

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
$logTxt = Join-Path $edk "build_iommu_$($Target)_$Tag.txt"
Push-Location $edk
cmd /c "python -u BaseTools\Source\Python\build\build.py -p Sse42HvIommu\Sse42HvDxe\Sse42HvDxe.dsc -a X64 -t CLANGPDB -b $Target -n 4 > `"$logTxt`" 2>&1"
$rc = $LASTEXITCODE
Pop-Location
$efi = Join-Path $edk "Build\Sse42HvIommu\${Target}_CLANGPDB\X64\Sse42HvDxe.efi"
if ($rc -ne 0 -or -not (Test-Path $efi)) {
  Write-Output "BUILD FAILED ($Target) rc=$rc - see $logTxt"
  if (Test-Path $logTxt) { Get-Content $logTxt -Tail 40 }
  exit 1
}
if (Test-Path $logTxt) {
  $tail = Get-Content $logTxt -Tail 60
  if (($tail | Select-String -SimpleMatch '- Failed -').Count -gt 0) {
    Write-Output "BUILD FAILED ($Target) - '- Failed -' in $logTxt"
    Get-Content $logTxt -Tail 40
    exit 1
  }
}

Copy-Item $efi (Join-Path $b "Sse42HvDxe_$Tag.efi") -Force
$tagEfi = Join-Path $b "Sse42HvDxe_$Tag.efi"
$h = (Get-FileHash $tagEfi -Algorithm SHA256).Hash
Write-Output ("driver    : {0}  {1:N0} B  sha256={2}" -f $tagEfi, (Get-Item $tagEfi).Length, $h)
