# PRIVATE build of Sse42HvDxe from the v33 linked worktree.
#
#   powershell -ExecutionPolicy Bypass -File tools\build_v33.ps1 [-Target RELEASE] [-Profile prod|diag|lin|lindiag|base] [-Repo <path>]
#
# Why a private package: several agents share edkenv\edk2.  Sources are copied
# into Sse42HvV33\Sse42HvDxe (its own DSC/INF carry a renamed platform and
# output path), so the shared Sse42Hv package and every other agent's build are
# untouched and two builds can run without clobbering each other.
#
# Profiles:
#   prod    : the shipping configuration.  DEBUG_ERROR only
#             (PcdDebugPrintErrorLevel 0x80000000), exit stats / hot-path trace
#             OFF, LinuxDropIoApic=FALSE.  This is the A/B "fixed" arm.
#   diag    : prod PCDs plus ERROR|INFO and PcdSse42HvExitStats +
#             PcdSse42HvHotPathTrace TRUE - the image that prints the exit
#             heartbeat, the root-RFLAGS.IF counter and the CR3 trace.
#   lin     : prod + LinuxDropIoApic=TRUE (Linux lifeboat rigs).
#   lindiag : diag + LinuxDropIoApic=TRUE.
#   base    : NO PCD edits at all - used with -Repo pointing at a pristine
#             master worktree, for a byte-faithful baseline arm of the Windows
#             A/B (master's own 0x80000040 + unconditional CR3 trace).
#
# Artifacts land in bochstest\ as Sse42HvDxe_v33<profile>.efi with a printed
# SHA256; containers are built separately with tools\repack_container.py.
param(
    [string]$Target = "RELEASE",
    [ValidateSet("prod", "diag", "lin", "lindiag", "s3test", "base", "x2")][string]$Profile = "prod",
    [string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe-v33",
    # Only for a coordinated build while another agent owns the rigs: the
    # build itself is CPU-only and touches a private package, so it cannot
    # corrupt their run - it only costs it wall time.
    [switch]$SkipBusyCheck
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$edk  = Join-Path $root "edkenv\edk2"
$nasm = Join-Path $root "tools\nasm-3.02"
$make = "C:\Program Files (x86)\Sysprogs\VisualGDB"
$b    = Join-Path $root "bochstest"
$pkgSrc = Join-Path $edk "Sse42Hv"
$pkg    = Join-Path $edk "Sse42HvV33"

if (-not (Test-Path (Join-Path $Repo "hw/vmx/VmxExit.c"))) { throw "missing worktree: $Repo" }
if (-not (Test-Path $pkgSrc)) { throw "missing shared package: $pkgSrc" }

# 0) refuse to build while a rig is running (another agent may own it),
#    unless the caller explicitly coordinated the overlap (see param).
if (-not $SkipBusyCheck) {
    $busy = @(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'" -ErrorAction SilentlyContinue)
    if ($busy.Count -gt 0) {
        $busy | ForEach-Object { Write-Host ("BUSY bochs pid={0} cmd={1}" -f $_.ProcessId, $_.CommandLine) }
        throw "refusing to build while a rig is running"
    }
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

# 3) re-root the package references Sse42Hv/ -> Sse42HvV33/
foreach ($f in @((Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"),
                 (Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.inf"))) {
    $t = [System.IO.File]::ReadAllText($f)
    $t = $t.Replace("Sse42Hv/", "Sse42HvV33/")
    [System.IO.File]::WriteAllText($f, $t)
}

# 4) private output dir + the PCDs under test (synced DSC only)
$dsc = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
$txt = [System.IO.File]::ReadAllText($dsc)
$txt = $txt.Replace("OUTPUT_DIRECTORY               = Build/Sse42Hv",
                    "OUTPUT_DIRECTORY               = Build/Sse42HvV33")

if ($Profile -ne "base") {
    $linuxVal = $(if ($Profile -in @("lin", "lindiag", "s3test", "x2")) { "TRUE" } else { "FALSE" })
    $statsVal = $(if ($Profile -in @("diag", "lindiag", "s3test")) { "TRUE" } else { "FALSE" })
    $dbgVal   = $(if ($Profile -in @("diag", "lindiag", "s3test")) { "0x80000040" } else { "0x80000000" })
    $txt = [regex]::Replace($txt, "(PcdSse42HvLinuxDropIoApic\|)(TRUE|FALSE)", "`${1}$linuxVal")
    $txt = [regex]::Replace($txt, "(PcdSse42HvExitStats\|)(TRUE|FALSE)", "`${1}$statsVal")
    $txt = [regex]::Replace($txt, "(PcdSse42HvHotPathTrace\|)(TRUE|FALSE)", "`${1}$statsVal")
    $txt = [regex]::Replace($txt, "(PcdDebugPrintErrorLevel\|)0x[0-9A-Fa-f]+", "`${1}$dbgVal")
    $txt = [regex]::Replace($txt, "(PcdFixedDebugPrintErrorLevel\|)0x[0-9A-Fa-f]+", "`${1}$dbgVal")
    $x2Val = $(if ($Profile -eq "x2") { "TRUE" } else { "FALSE" }); $txt = [regex]::Replace($txt, "(PcdSse42HvForceX2ApicPlatform\|)(TRUE|FALSE)", "`${1}$x2Val")
    $txt = [regex]::Replace($txt, "(PcdSse42HvHideSse41\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvTestTriggerS3\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvKvmCompat\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvCpuGateFault\|)(0|1)", '${1}0')
    $armVal  = $(if ($Profile -eq "s3test") { "TRUE" } else { "FALSE" })
    Write-Output ("private DSC: profile={0} debug={1} ExitStats={2} HotPathTrace={3} LinuxDropIoApic={4} TestTriggerS3=FALSE KvmCompat=FALSE CpuGateFault=0" -f $Profile, $dbgVal, $statsVal, $statsVal, $linuxVal)
} else {
    Write-Output "private DSC: profile=base (no PCD rewrites: the repo's own values)"
}
[System.IO.File]::WriteAllText($dsc, $txt)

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
$logTxt = Join-Path $edk "build_v33_$($Target)_$($Profile).txt"
Write-Output "=== building $Target ($Profile) in private package Sse42HvV33 ==="
$sw = [Diagnostics.Stopwatch]::StartNew()
Push-Location $edk
cmd /c "python -u BaseTools\Source\Python\build\build.py -p Sse42HvV33\Sse42HvDxe\Sse42HvDxe.dsc -a X64 -t CLANGPDB -b $Target -n 4 > `"$logTxt`" 2>&1"
$rc = $LASTEXITCODE
Pop-Location
$sw.Stop()
Write-Output ("build rc={0} wall={1:N1}s" -f $rc, $sw.Elapsed.TotalSeconds)
$efi = Join-Path $edk "Build\Sse42HvV33\${Target}_CLANGPDB\X64\Sse42HvDxe.efi"
if ($rc -ne 0 -or -not (Test-Path $efi)) {
    Write-Output "BUILD FAILED ($Target/$Profile) rc=$rc - see $logTxt"
    if (Test-Path $logTxt) { Get-Content $logTxt -Tail 60 }
    exit 1
}
if (Test-Path $logTxt) {
    $tail = Get-Content $logTxt -Tail 80
    if (($tail | Select-String -SimpleMatch '- Failed -').Count -gt 0) {
        Write-Output "BUILD FAILED ($Target/$Profile) - '- Failed -' in $logTxt"
        Get-Content $logTxt -Tail 40
        exit 1
    }
    $warn = @(Select-String -Path $logTxt -Pattern 'warning:' -ErrorAction SilentlyContinue)
    Write-Output ("compiler warnings: {0}" -f $warn.Count)
    $warn | Select-Object -First 15 | ForEach-Object { Write-Output ("  " + $_.Line.Trim()) }
}

$dest = Join-Path $b ("Sse42HvDxe_v33{0}.efi" -f $Profile)
Copy-Item $efi $dest -Force
$h = (Get-FileHash $dest -Algorithm SHA256).Hash
Write-Output ("driver    : {0}  {1:N0} B  sha256={2}" -f $dest, (Get-Item $dest).Length, $h)
exit 0

