# PRIVATE build of Sse42HvDxe from the v37 MERGED worktree (v36-sipi-dt +
# thruput).
#
#   powershell -ExecutionPolicy Bypass -File tools\build_v37.ps1 [-Profile prod|lin|diag|lindiag|s3test|x2|base|bench|benchmem|bench5k|benchlin]
#
# Same private-package scheme as tools\build_v35.ps1: sources are copied into
# edkenv\edk2\Sse42HvV37T (renamed platform + private output dir), so no other
# agent's package, build or output is touched.  Safe to run while other agents
# only READ the shared tree; -SkipBusyCheck lets it run while a rig is active
# (the build is CPU-only), at the cost of wall time for that rig.
#
# Profiles (all RELEASE CLANGPDB unless -Target says otherwise):
#   prod      : shipping PCDs.  DEBUG_ERROR only, no exit stats/hot trace,
#               LinuxDropIoApic=FALSE, DebugPropertyMask=0x6 (ASSERT off,
#               print+code ON - 0x4 would silence every DEBUG line).
#   lin       : prod + LinuxDropIoApic=TRUE (Linux lifeboat rigs).
#   diag      : prod + ERROR|INFO + ExitStats + HotPathTrace, ASSERT ON (0x7).
#   lindiag   : diag + LinuxDropIoApic=TRUE.
#   s3test    : diag + S3TestArm=TRUE (Clover 2-CPU S3 rig), LinuxDropIoApic.
#   x2        : prod + ForceX2ApicPlatform=TRUE + LinuxDropIoApic (x2APIC rig).
#   base      : no PCD rewrites at all (byte-faithful baseline arm).
#   bench     : prod + -DSSE42HV_EXIT_BENCH=1 + ExitBenchCount=20000, mode 0
#               (register-form PCMPISTRI storm; the measurement image).
#   benchmem  : bench with mode 1 (memory-form storm: adds the data page walk).
#   bench5k   : bench with count 5000 (pilot sizing).
#   benchlin  : bench + LinuxDropIoApic=TRUE (Linux rig, OVMF/Clover /init).
param(
    [string]$Target = "RELEASE",
    [ValidateSet("prod", "lin", "diag", "lindiag", "s3test", "x2", "base",
                 "bench", "benchmem", "bench5k", "benchlin", "benchdiag")]
    [string]$Profile = "prod",
    [int]$BenchCount = 20000,
    [string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe-v37",
    [switch]$SkipBusyCheck
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$edk  = Join-Path $root "edkenv\edk2"
$nasm = Join-Path $root "tools\nasm-3.02"
$make = "C:\Program Files (x86)\Sysprogs\VisualGDB"
$b    = Join-Path $root "bochstest"
$pkgSrc = Join-Path $edk "Sse42Hv"
$pkg    = Join-Path $edk "Sse42HvV37T"

if (-not (Test-Path (Join-Path $Repo "hw/vmx/VmxExit.c"))) { throw "missing worktree: $Repo" }
if (-not (Test-Path $pkgSrc)) { throw "missing shared package: $pkgSrc" }

if (-not $SkipBusyCheck) {
    $busy = @(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'" -ErrorAction SilentlyContinue)
    if ($busy.Count -gt 0) {
        $busy | ForEach-Object { Write-Host ("BUSY bochs pid={0}" -f $_.ProcessId) }
        throw "refusing to build while a rig is running (pass -SkipBusyCheck if coordinated)"
    }
}

# 1) fresh private package copy
if (Test-Path $pkg) { Remove-Item -Recurse -Force $pkg }
Copy-Item $pkgSrc $pkg -Recurse

# 2) sync driver sources from the private worktree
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
Get-ChildItem (Join-Path $Repo "Sse42HvSerialLib") -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item $_.FullName (Join-Path $pkg "Sse42HvSerialLib") -Force
}
Write-Output "synced $synced root source files from $Repo"

# 3) re-root package references Sse42Hv/ -> Sse42HvV37T/ in EVERY inf/dsc.
#    The serial library's INF names Sse42Hv/Sse42HvDxe/Sse42HvDxe.dec (the ring
#    PCDs live there), so re-rooting only the driver's DSC/INF would leave the
#    library pointing at the SHARED DEC, which lacks the new PCDs -> build
#    error 3000.
foreach ($f in @(Get-ChildItem $pkg -Recurse -File -Include *.inf, *.dsc)) {
    $t = [System.IO.File]::ReadAllText($f.FullName)
    if ($t.Contains("Sse42Hv/")) {
        [System.IO.File]::WriteAllText($f.FullName, $t.Replace("Sse42Hv/", "Sse42HvV37T/"))
    }
}

# 4) private output dir + the PCDs under test
$dscPath = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
$txt = [System.IO.File]::ReadAllText($dscPath)
$txt = $txt.Replace("OUTPUT_DIRECTORY               = Build/Sse42Hv",
                    "OUTPUT_DIRECTORY               = Build/Sse42HvV37T")

$isBench = $Profile -in @("bench", "benchmem", "bench5k", "benchlin", "benchdiag")

if ($Profile -ne "base") {
    $linuxVal = $(if ($Profile -in @("lin", "lindiag", "s3test", "x2", "benchlin")) { "TRUE" } else { "FALSE" })
    $statsVal = $(if ($Profile -in @("diag", "lindiag", "s3test")) { "TRUE" } else { "FALSE" })
    $dbgVal   = $(if ($Profile -in @("diag", "lindiag", "s3test")) { "0x80000040" } else { "0x80000000" })
    # 0x6, not 0x4: 0x4 clears BIT1 (DEBUG_PRINT_ENABLED) as well as BIT0, so
    # the "ASSERT off" image could not print a single DEBUG line.
    $propVal  = $(if ($Profile -in @("diag", "lindiag", "s3test")) { "0x7" } else { "0x6" })
    $txt = [regex]::Replace($txt, "(PcdSse42HvLinuxDropIoApic\|)(TRUE|FALSE)", "`${1}$linuxVal")
    $txt = [regex]::Replace($txt, "(PcdSse42HvExitStats\|)(TRUE|FALSE)", "`${1}$statsVal")
    $txt = [regex]::Replace($txt, "(PcdSse42HvHotPathTrace\|)(TRUE|FALSE)", "`${1}$statsVal")
    $txt = [regex]::Replace($txt, "(PcdDebugPrintErrorLevel\|)0x[0-9A-Fa-f]+", "`${1}$dbgVal")
    $txt = [regex]::Replace($txt, "(PcdFixedDebugPrintErrorLevel\|)0x[0-9A-Fa-f]+", "`${1}$dbgVal")
    $txt = [regex]::Replace($txt, "(PcdDebugPropertyMask\|)0x[0-9A-Fa-f]+", "`${1}$propVal")
    $txt = [regex]::Replace($txt, "(PcdSse42HvVm86GpHalt\|)(TRUE|FALSE)", '${1}FALSE')
    $x2Val = $(if ($Profile -eq "x2") { "TRUE" } else { "FALSE" })
    $txt = [regex]::Replace($txt, "(PcdSse42HvForceX2ApicPlatform\|)(TRUE|FALSE)", "`${1}$x2Val")
    $txt = [regex]::Replace($txt, "(PcdSse42HvHideSse41\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvTestTriggerS3\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvKvmCompat\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvCpuGateFault\|)(0|1)", '${1}0')
    $armVal  = $(if ($Profile -eq "s3test") { "TRUE" } else { "FALSE" })
    # v37 levers: the per-exit diagnostics are compiled out of a shipped image.
    # Keep them in the diagnostic profiles, where their evidence is the point.
    $diagPcd = $(if ($Profile -in @("diag", "lindiag", "s3test", "benchdiag")) { "TRUE" } else { "FALSE" })
    $txt = [regex]::Replace($txt, "(PcdSse42HvGprBracket\|)(TRUE|FALSE)", "`${1}$diagPcd")
    $txt = [regex]::Replace($txt, "(PcdSse42HvExitDiag\|)(TRUE|FALSE)", "`${1}$diagPcd")

    # Exit-path benchmark: count + form, and the compile gate itself.
    $benchVal  = $(if ($isBench) { "$BenchCount" } else { "0" })
    if ($Profile -eq "bench5k") { $benchVal = "$BenchCount" }
    $modeVal   = $(if ($Profile -in @("benchmem")) { "1" } else { "0" })
    $txt = [regex]::Replace($txt, "(PcdSse42HvExitBenchCount\|)\d+", "`${1}$benchVal")
    $txt = [regex]::Replace($txt, "(PcdSse42HvExitBenchMode\|)\d+", "`${1}$modeVal")
    $gateVal = $(if ($isBench) { "1" } else { "0" })
    $txt = $txt.Replace("-DSSE42HV_EXIT_BENCH=0", "-DSSE42HV_EXIT_BENCH=$gateVal")

    Write-Output ("private DSC: profile={0} debug={1} propmask={2} ExitStats={3} LinuxDropIoApic={4} bench={5} mode={6} gate={7}" -f `
        $Profile, $dbgVal, $propVal, $statsVal, $linuxVal, $benchVal, $modeVal, $gateVal)
} else {
    Write-Output "private DSC: profile=base (no PCD rewrites)"
}
[System.IO.File]::WriteAllText($dscPath, $txt)

# 5) environment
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
$logTxt = Join-Path $edk "build_v37t_$($Target)_$($Profile).txt"
Write-Output "=== building $Target ($Profile) in private package Sse42HvV37T ==="
$sw = [Diagnostics.Stopwatch]::StartNew()
Push-Location $edk
cmd /c "python -u BaseTools\Source\Python\build\build.py -p Sse42HvV37T\Sse42HvDxe\Sse42HvDxe.dsc -a X64 -t CLANGPDB -b $Target -n 4 > `"$logTxt`" 2>&1"
$rc = $LASTEXITCODE
Pop-Location
$sw.Stop()
Write-Output ("build rc={0} wall={1:N1}s" -f $rc, $sw.Elapsed.TotalSeconds)
$efi = Join-Path $edk "Build\Sse42HvV37T\${Target}_CLANGPDB\X64\Sse42HvDxe.efi"
if ($rc -ne 0 -or -not (Test-Path $efi)) {
    Write-Output "BUILD FAILED ($Target/$Profile) rc=$rc - see $logTxt"
    if (Test-Path $logTxt) { Get-Content $logTxt -Tail 80 }
    exit 1
}
if (Test-Path $logTxt) {
    $tail = Get-Content $logTxt -Tail 120
    if (($tail | Select-String -SimpleMatch '- Failed -').Count -gt 0) {
        Write-Output "BUILD FAILED ($Target/$Profile) - '- Failed -' in $logTxt"
        Get-Content $logTxt -Tail 60
        exit 1
    }
    $warn = @(Select-String -Path $logTxt -Pattern 'warning:' -ErrorAction SilentlyContinue)
    Write-Output ("compiler warnings: {0}" -f $warn.Count)
    $warn | Select-Object -First 15 | ForEach-Object { Write-Output ("  " + $_.Line.Trim()) }
}

$dest = Join-Path $b ("Sse42HvDxe_v37{0}.efi" -f $Profile)
Copy-Item $efi $dest -Force
$h = (Get-FileHash $dest -Algorithm SHA256).Hash
Write-Output ("driver    : {0}  {1:N0} B  sha256={2}" -f $dest, (Get-Item $dest).Length, $h)
exit 0

