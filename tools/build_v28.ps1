# PRIVATE build of Sse42HvDxe from the v28-verify linked worktree (V28 audit).
#
#   powershell -ExecutionPolicy Bypass -File tools\build_v28.ps1 [-Target RELEASE] [-Profile lin]
#
# Why a private package: several agents share edkenv\edk2.  The shared Sse42Hv
# package is copied into Sse42HvV28\Sse42HvDxe (its own DSC/INF carry a renamed
# platform and output path), so the shared package and every other agent's
# build are untouched and two builds cannot clobber each other.
#
# Profiles (matching the v30 rig split):
#   lin    : PcdSse42HvLinuxDropIoApic=TRUE  - the Linux /init and S3 rigs.
#   prod   : PcdSse42HvLinuxDropIoApic=FALSE - the Windows / KD guest.
#   x2apic : ForceX2ApicPlatform=TRUE + LinuxDropIoApic=TRUE - the Linux
#            x2APIC profile check (MADT type-9 + APIC_BASE[10]=1).
#
# Artifacts: bochstest\Sse42HvDxe_v28<profile>.efi with the SHA256 printed, and
# a copy in out\.
param(
    [string]$Target = "RELEASE",
    [ValidateSet("lin", "prod", "x2apic")][string]$Profile = "lin",
    [string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe-v28"
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$edk  = Join-Path $root "edkenv\edk2"
$nasm = Join-Path $root "tools\nasm-3.02"
$make = "C:\Program Files (x86)\Sysprogs\VisualGDB"
$b    = Join-Path $root "bochstest"
$pkgSrc = Join-Path $edk "Sse42Hv"
$pkg    = Join-Path $edk "Sse42HvV28"

if (-not (Test-Path (Join-Path $Repo "hw/vmx/VmxExit.c"))) { throw "missing worktree: $Repo" }
if (-not (Test-Path (Join-Path $pkgSrc "Sse42HvDxe"))) { throw "missing shared package: $pkgSrc" }

# 0) refuse to build while a rig is running (the rig owner may need the CPU)
$busy = @(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'" -ErrorAction SilentlyContinue)
if ($busy.Count -gt 0) {
    $busy | ForEach-Object { Write-Host ("BUSY bochs pid={0} cmd={1}" -f $_.ProcessId, $_.CommandLine) }
    throw "refusing to build while a rig is running"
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

# 3) re-root the package references Sse42Hv/ -> Sse42HvV28/
foreach ($f in @((Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"),
                 (Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.inf"))) {
    $t = [System.IO.File]::ReadAllText($f)
    $t = $t.Replace("Sse42Hv/", "Sse42HvV28/")
    [System.IO.File]::WriteAllText($f, $t)
}

# 4) private output dir + the PCDs under test (synced DSC only)
$dsc = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
$txt = [System.IO.File]::ReadAllText($dsc)
$txt = $txt.Replace("OUTPUT_DIRECTORY               = Build/Sse42Hv",
                    "OUTPUT_DIRECTORY               = Build/Sse42HvV28")
$linuxVal = $(if ($Profile -in @("lin", "x2apic")) { "TRUE" } else { "FALSE" })
$x2Val    = $(if ($Profile -eq "x2apic") { "TRUE" } else { "FALSE" })
$txt = [regex]::Replace($txt, "(PcdSse42HvLinuxDropIoApic\|)(TRUE|FALSE)", "`${1}$linuxVal")
$txt = [regex]::Replace($txt, "(PcdSse42HvTestTriggerS3\|)(TRUE|FALSE)", '${1}FALSE')
$txt = [regex]::Replace($txt, "(PcdSse42HvForceX2ApicPlatform\|)(TRUE|FALSE)", "`${1}$x2Val")
$txt = [regex]::Replace($txt, "(PcdSse42HvKvmCompat\|)(TRUE|FALSE)", '${1}FALSE')
$txt = [regex]::Replace($txt, "(PcdSse42HvCpuGateFault\|)(0|1)", '${1}0')
[System.IO.File]::WriteAllText($dsc, $txt)
Write-Output ("private DSC: profile={0} LinuxDropIoApic={1} ForceX2ApicPlatform={2} TestTriggerS3=FALSE KvmCompat=FALSE CpuGateFault=0" -f $Profile, $linuxVal, $x2Val)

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
$logTxt = Join-Path $edk "build_v28_$($Target)_$Profile.txt"
Write-Output "=== building $Target ($Profile) in private package Sse42HvV28 ==="
$sw = [Diagnostics.Stopwatch]::StartNew()
Push-Location $edk
cmd /c "python -u BaseTools\Source\Python\build\build.py -p Sse42HvV28\Sse42HvDxe\Sse42HvDxe.dsc -a X64 -t CLANGPDB -b $Target -n 4 > `"$logTxt`" 2>&1"
$rc = $LASTEXITCODE
Pop-Location
$sw.Stop()
Write-Output ("build rc={0} wall={1:N1}s" -f $rc, $sw.Elapsed.TotalSeconds)
$efi = Join-Path $edk "Build\Sse42HvV28\${Target}_CLANGPDB\X64\Sse42HvDxe.efi"
if ($rc -ne 0 -or -not (Test-Path $efi)) {
    Write-Output "BUILD FAILED ($Target/$Profile) rc=$rc - see $logTxt"
    if (Test-Path $logTxt) { Get-Content $logTxt -Tail 40 }
    exit 1
}
if (Test-Path $logTxt) {
    $tail = Get-Content $logTxt -Tail 60
    if (($tail | Select-String -SimpleMatch '- Failed -').Count -gt 0) {
        Write-Output "BUILD FAILED ($Target/$Profile) - '- Failed -' in $logTxt"
        Get-Content $logTxt -Tail 40
        exit 1
    }
    $warn = @(Select-String -Path $logTxt -Pattern 'warning:' -ErrorAction SilentlyContinue)
    Write-Output ("compiler warnings: {0}" -f $warn.Count)
    $warn | Select-Object -First 12 | ForEach-Object { Write-Output ("  " + $_.Line.Trim()) }
}

$dest = Join-Path $b ("Sse42HvDxe_v28{0}.efi" -f $Profile)
Copy-Item $efi $dest -Force
Copy-Item $efi (Join-Path $root ("out\Sse42HvDxe_v28{0}_{1}.efi" -f $Profile, $Target)) -Force
$h = (Get-FileHash $dest -Algorithm SHA256).Hash
Write-Output ("driver    : {0}  {1:N0} B  sha256={2}" -f $dest, (Get-Item $dest).Length, $h)
exit 0
