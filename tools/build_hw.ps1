# PRIVATE build of Sse42HvDxe from the hw worktree (work\Sse42HvDxe_hw:
# release serial switch + hardware ConOut milestones + hardware S3 profile).
#
#   powershell -ExecutionPolicy Bypass -File tools\build_hw.ps1 `
#       -Profile hw|silent|prod|lin|diag|lindiag|s3test|x2|base
#
# Same private-package scheme as build_v56: sources are copied into
# edkenv\edk2\Sse42HvHW (renamed platform + private output dir), so no other
# agent's package, build or output is touched.
#
# Profiles:
#   hw     : THE DELIVERABLE. DebugPropertyMask=0x6 (PRINT+CODE, ASSERT off),
#            SerialLog=FALSE (no UART I/O at all), HwConsole=TRUE (ConOut
#            milestones, 15 s hold), S3Enable+S3TestArm TRUE (S3 offered,
#            multi-CPU park allowed), xAPIC platform (ForceX2ApicPlatform
#            FALSE - Windows needs xAPIC, there is no IOMMU), WakeChainPorts
#            FALSE (never touch 0x4FA..0x4FD on real hardware), ring OFF.
#   silent : prod + SerialLog=FALSE, HwConsole=FALSE.  A/B control for the
#            "serial off changes only the transport" claim.
#   prod   : shipping PCDs (serial ON, S3 off), DebugPropertyMask=0x6,
#            ERROR | the one-shot milestone level (DEBUG_EVENT).
#   lin    : prod + LinuxDropIoApic.
#   diag   : prod + DEBUG INFO + ExitStats + HotPathTrace, ASSERT ON.
#   lindiag: diag + LinuxDropIoApic.
#   s3test : diag + S3TestArm + S3Enable + S3WakeChainPorts + LinuxDropIoApic.
#   x2     : prod + ForceX2ApicPlatform + LinuxDropIoApic.
#   base   : no PCD rewrites at all.
#   panic  : hw profile + PcdSse42HvPanicTest=1 (the first BSP VM exit forces
#            HandleTripleFault once, so the panic screen can be proven in Bochs).
param(
    [string]$Target = "RELEASE",
    [ValidateSet("hw", "silent", "prod", "lin", "diag", "lindiag", "s3test", "x2", "base", "panic", "gfxpanic", "gfxvbe")]
    [string]$Profile = "hw",
    [string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe_hw",
    [switch]$SkipBusyCheck,
    #
    # 2026-12-06: nested protected mode inside the firmware thunk
    # (PcdSse42HvThunkNestedPm) and the entry-time launch it is meant to make
    # possible.  Both default FALSE so every existing profile builds exactly
    # what it built before; the DUET+CSM entry probe passes both.
    #
    [switch]$NestedPm,
    [switch]$EntryLaunch
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$edk  = Join-Path $root "edkenv\edk2"
$nasm = Join-Path $root "tools\nasm-3.02"
$make = "C:\Program Files (x86)\Sysprogs\VisualGDB"
$b    = Join-Path $root "bochstest"
$pkgSrc = Join-Path $edk "Sse42Hv"
$pkg    = Join-Path $edk "Sse42HvHW"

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

# 3) re-root package references Sse42Hv/ -> Sse42HvHW/ in EVERY inf/dsc.
foreach ($f in @(Get-ChildItem $pkg -Recurse -File -Include *.inf, *.dsc)) {
    $t = [System.IO.File]::ReadAllText($f.FullName)
    if ($t.Contains("Sse42Hv/")) {
        [System.IO.File]::WriteAllText($f.FullName, $t.Replace("Sse42Hv/", "Sse42HvHW/"))
    }
}

# 4) private output dir + the PCDs under test
$dscPath = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
$txt = [System.IO.File]::ReadAllText($dscPath)
$txt = $txt.Replace("OUTPUT_DIRECTORY               = Build/Sse42Hv",
                    "OUTPUT_DIRECTORY               = Build/Sse42HvHW")

$debugChecks = $(if ($Profile -in @("diag", "lindiag", "s3test")) { 1 } else { 0 })
$txt = $txt.Replace("-DSSE42HV_EXIT_BENCH=0",
    "-DSSE42HV_EXIT_BENCH=0 -DSSE42HV_DEBUG_CHECKS=$debugChecks")

if ($Profile -ne "base") {
    $diagLike = $Profile -in @("diag", "lindiag", "s3test")
    $linuxVal = $(if ($Profile -in @("lin", "lindiag", "s3test", "x2")) { "TRUE" } else { "FALSE" })
    $statsVal = $(if ($diagLike) { "TRUE" } else { "FALSE" })
    # ERROR | DEBUG_EVENT (the one-shot milestone level, see Internal.h);
    # diagnostic builds add INFO.  Not ERROR|INFO: INFO is used in the
    # VM-exit path (Sse42HvDxe.dsc's v32 note).
    $dbgVal   = $(if ($diagLike) { "0x80080040" } else { "0x80080000" })
    # 0x6, not 0x4: 0x4 clears BIT1 (DEBUG_PRINT_ENABLED) as well as BIT0.
    # The hardware profile keeps 0x6 - the serial switch moves the bytes, it
    # must not touch this mask.
    $propVal  = $(if ($diagLike) { "0x7" } else { "0x6" })
    $txt = [regex]::Replace($txt, "(PcdSse42HvLinuxDropIoApic\|)(TRUE|FALSE)", "`${1}$linuxVal")
    $txt = [regex]::Replace($txt, "(PcdSse42HvExitStats\|)(TRUE|FALSE)", "`${1}$statsVal")
    $txt = [regex]::Replace($txt, "(PcdSse42HvHotPathTrace\|)(TRUE|FALSE)", "`${1}$statsVal")
    $txt = [regex]::Replace($txt, "(PcdSse42HvExitDiag\|)(TRUE|FALSE)", "`${1}$statsVal")
    $txt = [regex]::Replace($txt, "(PcdDebugPrintErrorLevel\|)0x[0-9A-Fa-f]+", "`${1}$dbgVal")
    $txt = [regex]::Replace($txt, "(PcdFixedDebugPrintErrorLevel\|)0x[0-9A-Fa-f]+", "`${1}$dbgVal")
    $txt = [regex]::Replace($txt, "(PcdDebugPropertyMask\|)0x[0-9A-Fa-f]+", "`${1}$propVal")
    $txt = [regex]::Replace($txt, "(PcdSse42HvVm86GpHalt\|)(TRUE|FALSE)", '${1}FALSE')
    # 2026-12-06: nested protected mode inside the thunk / entry-time launch.
    $npmVal = $(if ($NestedPm) { "TRUE" } else { "FALSE" })
    $txt = [regex]::Replace($txt, "(PcdSse42HvThunkNestedPm\|)(TRUE|FALSE)", "`${1}$npmVal")
    $entryVal = $(if ($EntryLaunch) { "TRUE" } else { "FALSE" })
    $txt = [regex]::Replace($txt, "(PcdSse42HvLaunchAtEntry\|)(TRUE|FALSE)", "`${1}$entryVal")
    $x2Val = $(if ($Profile -eq "x2") { "TRUE" } else { "FALSE" })
    $txt = [regex]::Replace($txt, "(PcdSse42HvForceX2ApicPlatform\|)(TRUE|FALSE)", "`${1}$x2Val")
    $txt = [regex]::Replace($txt, "(PcdSse42HvHideSse41\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvTestTriggerS3\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvKvmCompat\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvCpuGateFault\|)(0|1)", '${1}0')
    # 2026-12-04: hardware profile arms S3 (both switches).  Every rig profile
    # keeps the v56 values so the six-rig regression is comparable.
    $armVal  = $(if ($Profile -in @("s3test", "hw", "panic")) { "TRUE" } else { "FALSE" })
    $s3Val   = $(if ($Profile -in @("s3test", "hw", "panic")) { "TRUE" } else { "FALSE" })
    # Only the Bochs rig reads the 0x4FA..0x4FD announce ports; real hardware
    # must never touch them.  hw keeps FALSE.
    $wakePortsVal = $(if ($Profile -eq "s3test") { "TRUE" } else { "FALSE" })
    $txt = [regex]::Replace($txt, "(PcdSse42HvS3WakeChainPorts\|)(TRUE|FALSE)", "`${1}$wakePortsVal")
    # Serial log transport: OFF only for the hardware profiles.
    $serialVal = $(if ($Profile -in @("hw", "silent", "panic")) { "FALSE" } else { "TRUE" })
    $txt = [regex]::Replace($txt, "(PcdSse42HvSerialLog\|)(TRUE|FALSE)", "`${1}$serialVal")
    # ConOut milestones: hardware profile only (panic builds keep them so the
    # entry banner and the panic screen are visible).
    $conVal = $(if ($Profile -in @("hw", "panic")) { "TRUE" } else { "FALSE" })
    $txt = [regex]::Replace($txt, "(PcdSse42HvHwConsole\|)(TRUE|FALSE)", "`${1}$conVal")
    $holdVal = $(if ($Profile -eq "hw") { "15000" } else { "0" })
    $txt = [regex]::Replace($txt, "(PcdSse42HvHwConsoleHoldMs\|)[0-9]+", "`${1}$holdVal")
    # Panic-path proof build: force HandleTripleFault once on the first guest
    # VM exit.  Every other profile keeps 0.
    $panicTestVal = $(if ($Profile -eq "panic") { "1" } elseif ($Profile -eq "gfxpanic") { "2" } elseif ($Profile -eq "gfxvbe") { "3" } else { "0" })
    $txt = [regex]::Replace($txt, "(PcdSse42HvPanicTest\|)[0-9]+", "`${1}$panicTestVal")
    # Ring transport must stay OFF in every image here (rig builds that need it
    # use the v56 profiles/scripts; a hardware image must not announce 0x4E0..).
    $txt = [regex]::Replace($txt, "(PcdSse42HvDebugTransport\|)[0-9]+", '${1}0')

    Write-Output ("private DSC: profile={0} dbg={1} propmask={2} SerialLog={3} HwConsole={4} HoldMs={5} S3Enable={6} S3TestArm={7} WakeChainPorts={8} x2={9} LinuxDropIoApic={10} Stats={11} DebugChecks={12} PanicTest={13} NestedPm={14} EntryLaunch={15}" -f `
        $Profile, $dbgVal, $propVal, $serialVal, $conVal, $holdVal, $s3Val, $armVal, $wakePortsVal, $x2Val, $linuxVal, $statsVal, $debugChecks, $panicTestVal, $npmVal, $entryVal)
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
$tag = "hw_$($Profile)"
$logTxt = Join-Path $edk "build_$tag.txt"
Write-Output "=== building $Target ($Profile, DebugChecks=$debugChecks) in private package Sse42HvHW ==="
$sw = [Diagnostics.Stopwatch]::StartNew()
Push-Location $edk
cmd /c "python -u BaseTools\Source\Python\build\build.py -p Sse42HvHW\Sse42HvDxe\Sse42HvDxe.dsc -a X64 -t CLANGPDB -b $Target -n 4 > `"$logTxt`" 2>&1"
$rc = $LASTEXITCODE
Pop-Location
$sw.Stop()
Write-Output ("build rc={0} wall={1:N1}s" -f $rc, $sw.Elapsed.TotalSeconds)
$efi = Join-Path $edk "Build\Sse42HvHW\${Target}_CLANGPDB\X64\Sse42HvDxe.efi"
if ($rc -ne 0 -or -not (Test-Path $efi)) {
    Write-Output "BUILD FAILED ($Target/$Profile) rc=$rc - see $logTxt"
    if (Test-Path $logTxt) { Get-Content $logTxt -Tail 100 }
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

$dest = Join-Path $b ("Sse42HvDxe_{0}.efi" -f $tag)
Copy-Item $efi $dest -Force
$h = (Get-FileHash $dest -Algorithm SHA256).Hash
Write-Output ("driver    : {0}  {1:N0} B  sha256={2}" -f $dest, (Get-Item $dest).Length, $h)
Write-Output ("autogen   : {0}" -f (Join-Path $edk "Build\Sse42HvHW\${Target}_CLANGPDB\X64\Sse42HvDxe\AutoGen.h"))
exit 0
