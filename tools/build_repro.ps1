# Reproducible private build for the reproduction campaign (A/B arms + Linux rigs).
#
#   powershell -ExecutionPolicy Bypass -File tools\build_repro.ps1 `
#       -Repo work\Sse42HvDxe -Label diag -Profile prod [-Target RELEASE]
#
# Private package edkenv\edk2\Sse42HvRepro: the shared Sse42Hv package is copied
# and never modified, so another agent's build/checkout is untouched (same
# pattern as tools\build_v30.ps1).
#
# Profiles (matching the v30 rig split):
#   prod : PcdSse42HvLinuxDropIoApic=FALSE - the Windows / KD guest.
#   lin  : PcdSse42HvLinuxDropIoApic=TRUE  - the Linux lifeboat rigs.
#
# Output: out\Sse42HvDxe_<Label>.efi (plus a copy in bochstest\) and the sha256.
param(
  [string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe",
  [Parameter(Mandatory = $true)][string]$Label,
  [ValidateSet("prod", "lin")][string]$Profile = "prod",
  [ValidateSet("RELEASE", "DEBUG")][string]$Target = "RELEASE"
)

$ErrorActionPreference = "Stop"
$root  = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$edk   = Join-Path $root "edkenv\edk2"
$nasm  = Join-Path $root "tools\nasm-3.02"
$make  = "C:\Program Files (x86)\Sysprogs\VisualGDB"
$b     = Join-Path $root "bochstest"
$pkgSrc = Join-Path $edk "Sse42Hv"
$pkg    = Join-Path $edk "Sse42HvRepro"
$outEfi = Join-Path $root "out\Sse42HvDxe_$Label.efi"

if (-not (Test-Path (Join-Path $Repo "hw/vmx/VmxExit.c"))) { throw "missing repo: $Repo" }

$busy = @(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'" -ErrorAction SilentlyContinue)
if ($busy.Count -gt 0) {
  $busy | ForEach-Object { Write-Host ("BUSY bochs pid={0}" -f $_.ProcessId) }
  throw "refusing to build while a rig is running"
}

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
Write-Host "synced $synced root source files from $Repo"

foreach ($f in @((Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"),
                 (Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.inf"))) {
  $t = [System.IO.File]::ReadAllText($f)
  $t = $t.Replace("Sse42Hv/", "Sse42HvRepro/")
  [System.IO.File]::WriteAllText($f, $t)
}
$dsc = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
$txt = [System.IO.File]::ReadAllText($dsc)
$txt = $txt.Replace("OUTPUT_DIRECTORY               = Build/Sse42Hv",
                    "OUTPUT_DIRECTORY               = Build/Sse42HvRepro")
$linuxVal = $(if ($Profile -eq "lin") { "TRUE" } else { "FALSE" })
$txt = [regex]::Replace($txt, "(PcdSse42HvLinuxDropIoApic\|)(TRUE|FALSE)", "`${1}$linuxVal")
$txt = [regex]::Replace($txt, "(PcdSse42HvTestTriggerS3\|)(TRUE|FALSE)", '${1}FALSE')
$txt = [regex]::Replace($txt, "(PcdSse42HvForceX2ApicPlatform\|)(TRUE|FALSE)", '${1}FALSE')
$txt = [regex]::Replace($txt, "(PcdSse42HvKvmCompat\|)(TRUE|FALSE)", '${1}FALSE')
$txt = [regex]::Replace($txt, "(PcdSse42HvCpuGateFault\|)(0|1)", '${1}0')
[System.IO.File]::WriteAllText($dsc, $txt)
Write-Host ("private DSC: profile={0} LinuxDropIoApic={1} target={2}" -f $Profile, $linuxVal, $Target)

$env:WORKSPACE       = $edk
$env:EDK_TOOLS_PATH  = Join-Path $edk "BaseTools"
$env:BASE_TOOLS_PATH = $env:EDK_TOOLS_PATH
$env:CONF_PATH       = Join-Path $edk "Conf"
$env:PYTHON_COMMAND  = "python"
$env:PYTHONPATH      = Join-Path $edk "BaseTools\Source\Python"
$env:PATH = "$nasm;" + (Join-Path $edk "BaseTools\Bin\Win32") + ";C:\Program Files\LLVM\bin;$make;" +
            (Join-Path $edk "BaseTools\BinWrappers\WindowsLike") + ";" + $env:PATH
$env:EDK_NO_MP = "1"

$logTxt = Join-Path $edk "build_repro_$($Label)_${Target}_$Profile.txt"
Write-Host "=== building $Target ($Profile) for $Label ==="
$sw = [Diagnostics.Stopwatch]::StartNew()
Push-Location $edk
cmd /c "python -u BaseTools\Source\Python\build\build.py -p Sse42HvRepro\Sse42HvDxe\Sse42HvDxe.dsc -a X64 -t CLANGPDB -b $Target -n 4 > `"$logTxt`" 2>&1"
$rc = $LASTEXITCODE
Pop-Location
$sw.Stop()
Write-Host ("build rc={0} wall={1:N1}s" -f $rc, $sw.Elapsed.TotalSeconds)

$efi = Join-Path $edk "Build\Sse42HvRepro\${Target}_CLANGPDB\X64\Sse42HvDxe.efi"
if ($rc -ne 0 -or -not (Test-Path $efi)) {
  Write-Host "BUILD FAILED - tail of $logTxt"
  if (Test-Path $logTxt) { Get-Content $logTxt -Tail 40 }
  exit 1
}
$tail = Get-Content $logTxt -Tail 80
if (($tail | Select-String -SimpleMatch '- Failed -').Count -gt 0) {
  Write-Host "BUILD FAILED - '- Failed -' in $logTxt"
  Get-Content $logTxt -Tail 40
  exit 1
}
$warn = @(Select-String -Path $logTxt -Pattern 'warning:' -ErrorAction SilentlyContinue)
Write-Host ("compiler warnings: {0}" -f $warn.Count)
$warn | Select-Object -First 10 | ForEach-Object { Write-Host ("  " + $_.Line.Trim()) }

New-Item -ItemType Directory -Force -Path (Join-Path $root "out") | Out-Null
Copy-Item $efi $outEfi -Force
Copy-Item $efi (Join-Path $b "Sse42HvDxe_$Label.efi") -Force
$h = (Get-FileHash $outEfi -Algorithm SHA256).Hash
$len = (Get-Item $outEfi).Length
Write-Host ("driver: {0}  {1:N0} B  sha256={2}" -f $outEfi, $len, $h)
Write-Host ("copy  : {0}" -f (Join-Path $b "Sse42HvDxe_$Label.efi"))
exit 0
