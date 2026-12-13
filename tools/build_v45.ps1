# PRIVATE build of Sse42HvDxe from the v44 MERGED worktree
# (work\Sse42HvDxe = master: v42-boot-path-fixes + v43-windows-ap-fix merged).
#
#   powershell -ExecutionPolicy Bypass -File tools\build_v44.ps1 `
#       -Profile prod|lin|diag|lindiag|s3test|x2|base [-Batch 0|1] [-Probe 0|1]
#
# Same private-package scheme as tools\build_v38a.ps1 / build_v38b.ps1: sources
# are copied into edkenv\edk2\Sse42HvV45 (renamed platform + private output
# dir), so no other agent's package, build or output is touched.
#
# Profiles:
#   prod   : shipping PCDs, DebugPropertyMask=0x6, ERROR printing only
#   lin    : prod + LinuxDropIoApic
#   diag   : prod + ERROR|INFO + ExitStats + HotPathTrace, ASSERT ON
#   lindiag: diag + LinuxDropIoApic
#   s3test : diag + S3TestArm (Clover 2-CPU S3) + S3Enable, LinuxDropIoApic
#   x2     : prod + ForceX2ApicPlatform + LinuxDropIoApic
#   base   : no PCD rewrites at all
#
# -Batch 1 compiles the #UD exit batching loop in (verify-only arm: the
# shipping default is 0, i.e. compiled out).  The output name carries the flag.
param(
    [string]$Target = "RELEASE",
    [ValidateSet("prod", "lin", "diag", "lindiag", "s3test", "x2", "x2diag", "base")]
    [string]$Profile = "prod",
    [ValidateSet(0, 1)]
    [int]$Batch = 0,
    [ValidateSet(0, 1)]
    [int]$If1Stop = 0,
    [ValidateSet(0, 1)]
    [int]$Probe = 0,
    [ValidateSet(0, 1)]
    [int]$ApTrace = 0,
    [string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe",
    [switch]$SkipBusyCheck
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$edk  = Join-Path $root "edkenv\edk2"
$nasm = Join-Path $root "tools\nasm-3.02"
$make = "C:\Program Files (x86)\Sysprogs\VisualGDB"
$b    = Join-Path $root "bochstest"
$pkgSrc = Join-Path $edk "Sse42Hv"
$pkg    = Join-Path $edk "Sse42HvV45"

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

# 3) re-root package references Sse42Hv/ -> Sse42HvV45/ in EVERY inf/dsc.
foreach ($f in @(Get-ChildItem $pkg -Recurse -File -Include *.inf, *.dsc)) {
    $t = [System.IO.File]::ReadAllText($f.FullName)
    if ($t.Contains("Sse42Hv/")) {
        [System.IO.File]::WriteAllText($f.FullName, $t.Replace("Sse42Hv/", "Sse42HvV45/"))
    }
}

# 4) private output dir + the PCDs under test
$dscPath = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
$txt = [System.IO.File]::ReadAllText($dscPath)
$txt = $txt.Replace("OUTPUT_DIRECTORY               = Build/Sse42Hv",
                    "OUTPUT_DIRECTORY               = Build/Sse42HvV45")

# The batching gate rides the same CC_FLAGS line the DSC already carries, so
# no repo churn.  It is applied for every profile (0 in the shipping builds).
$txt = $txt.Replace("-DSSE42HV_EXIT_BENCH=0",
    "-DSSE42HV_EXIT_BENCH=0 -DSSE42HV_EXIT_BATCH=$Batch -DSSE42HV_EXIT_BATCH_IF1_STOP=$If1Stop -DSSE42HV_EXIT_BATCH_PROBE=$Probe -DSSE42HV_AP_TRACE=$ApTrace -DSSE42HV_STEP_TRACE=$ApTrace")
if ($Batch -eq 1 -and $txt -notmatch "-DSSE42HV_EXIT_BATCH=1") {
    throw "failed to inject -DSSE42HV_EXIT_BATCH=1 into the DSC"
}

if ($Profile -ne "base") {
    $linuxVal = $(if ($Profile -in @("lin", "lindiag", "s3test", "x2", "x2diag")) { "TRUE" } else { "FALSE" })
    $statsVal = $(if ($Profile -in @("diag", "lindiag", "s3test", "x2diag")) { "TRUE" } else { "FALSE" })
    $dbgVal   = $(if ($Profile -in @("diag", "lindiag", "s3test", "x2diag")) { "0x80000040" } else { "0x80000000" })
    # 0x6, not 0x4: 0x4 clears BIT1 (DEBUG_PRINT_ENABLED) as well as BIT0.
    $propVal  = $(if ($Profile -in @("diag", "lindiag", "s3test", "x2diag")) { "0x7" } else { "0x6" })
    $txt = [regex]::Replace($txt, "(PcdSse42HvLinuxDropIoApic\|)(TRUE|FALSE)", "`${1}$linuxVal")
    $txt = [regex]::Replace($txt, "(PcdSse42HvExitStats\|)(TRUE|FALSE)", "`${1}$statsVal")
    $txt = [regex]::Replace($txt, "(PcdSse42HvHotPathTrace\|)(TRUE|FALSE)", "`${1}$statsVal")
    $txt = [regex]::Replace($txt, "(PcdDebugPrintErrorLevel\|)0x[0-9A-Fa-f]+", "`${1}$dbgVal")
    $txt = [regex]::Replace($txt, "(PcdFixedDebugPrintErrorLevel\|)0x[0-9A-Fa-f]+", "`${1}$dbgVal")
    $txt = [regex]::Replace($txt, "(PcdDebugPropertyMask\|)0x[0-9A-Fa-f]+", "`${1}$propVal")
    # V41: the shipping default is TRUE (halt on an unhandled VM86 #GP).  The
    # private build no longer forces it off; a bring-up arm can still edit the
    # DSC copy by hand.
    $txt = [regex]::Replace($txt, "(PcdSse42HvVm86GpHalt\|)(TRUE|FALSE)", '${1}FALSE')
    $x2Val = $(if ($Profile -in @("x2", "x2diag")) { "TRUE" } else { "FALSE" })
    $txt = [regex]::Replace($txt, "(PcdSse42HvForceX2ApicPlatform\|)(TRUE|FALSE)", "`${1}$x2Val")
    $txt = [regex]::Replace($txt, "(PcdSse42HvHideSse41\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvTestTriggerS3\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvKvmCompat\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvCpuGateFault\|)(0|1)", '${1}0')
    $armVal  = $(if ($Profile -eq "s3test") { "TRUE" } else { "FALSE" })
    #
    # V38A/P2-4: the SHIPPED DSC default is FALSE (the DEC default).  The rig
    # that actually exercises the S3 cycle re-arms it in its private build.
    #
    $s3Val   = $(if ($Profile -eq "s3test") { "TRUE" } else { "FALSE" })

    Write-Output ("private DSC: profile={0} debug={1} propmask={2} ExitStats={3} LinuxDropIoApic={4} x2={5} S3Enable={6} S3TestArm={7} batch={8}" -f `
        $Profile, $dbgVal, $propVal, $statsVal, $linuxVal, $x2Val, $s3Val, $armVal, $Batch)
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
$tag = "v45_$($Profile)"
if ($Batch -eq 1 -or $If1Stop -eq 1 -or $Probe -eq 1 -or $ApTrace -eq 1) { $tag += "_b$Batch" ; if ($If1Stop -eq 1) { $tag += "_i1" }; if ($Probe -eq 1) { $tag += "_p1" }; if ($ApTrace -eq 1) { $tag += "_at" } }
$logTxt = Join-Path $edk "build_$tag.txt"
Write-Output "=== building $Target ($Profile batch=$Batch if1stop=$If1Stop probe=$Probe) in private package Sse42HvV45 ==="
$sw = [Diagnostics.Stopwatch]::StartNew()
Push-Location $edk
cmd /c "python -u BaseTools\Source\Python\build\build.py -p Sse42HvV45\Sse42HvDxe\Sse42HvDxe.dsc -a X64 -t CLANGPDB -b $Target -n 4 > `"$logTxt`" 2>&1"
$rc = $LASTEXITCODE
Pop-Location
$sw.Stop()
Write-Output ("build rc={0} wall={1:N1}s" -f $rc, $sw.Elapsed.TotalSeconds)
$efi = Join-Path $edk "Build\Sse42HvV45\${Target}_CLANGPDB\X64\Sse42HvDxe.efi"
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

$dest = Join-Path $b ("Sse42HvDxe_{0}.efi" -f $tag)
Copy-Item $efi $dest -Force
$h = (Get-FileHash $dest -Algorithm SHA256).Hash
Write-Output ("driver    : {0}  {1:N0} B  sha256={2}" -f $dest, (Get-Item $dest).Length, $h)
exit 0



