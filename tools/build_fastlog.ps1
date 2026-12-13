# PRIVATE build of Sse42HvDxe from the fastlog linked worktree.
#
#   powershell -ExecutionPolicy Bypass -File tools\build_fastlog.ps1 `
#       [-Target RELEASE] [-Transport serial|ring] [-Logging prod|noisy] [-X2] [-Repo <path>]
#
# Why a private package: several agents share edkenv\edk2.  Sources are copied
# into Sse42HvFastLog\ (its own DSC/INF carry a renamed platform and output
# path), so the shared Sse42Hv package and every other agent's build are
# untouched and a build cannot clobber theirs.
#
# The three axes are independent, which is what the measurement needs:
#
#   -Transport serial : PcdSse42HvDebugTransport=0, ring base 0.  The 16550.
#   -Transport ring   : PcdSse42HvDebugTransport=1, ring base 0x3FF00000,
#                       0x11000 bytes (4 KiB header page + 64 KiB ring).
#                       Requires a Bochs built with BX_LOG_RING.
#   -Logging prod     : what ships after v32/A2 plus the one-shot milestone
#                       level - ERROR|DEBUG_EVENT, exit stats and hot-path
#                       trace OFF (52 KB of COM2 in a Clover S3 cycle instead
#                       of 293 KB).
#   -Logging noisy    : the v32 A/B "A2 off" logging - ERROR|INFO plus the
#                       exit-path heartbeat and CR3 trace (and the milestone
#                       level, so the summary lines survive too).  Used to
#                       re-run the A/B arm that crashed 3/4 with the slow
#                       transport.
#   -X2               : PcdSse42HvForceX2ApicPlatform + LinuxDropIoApic TRUE
#                       (the x2APIC Linux profile).
#
# Artifacts land in bochstest\ as Sse42HvDxe_<tag>_<transport>_<logging>[_x2].efi
# with the SHA256 printed; containers are built separately with
# tools\mk_container.py.
param(
    [string]$Target = "RELEASE",
    [ValidateSet("serial", "ring")][string]$Transport = "serial",
    [ValidateSet("prod", "noisy", "repo")][string]$Logging = "prod",
    [ValidateSet("repo", "on", "off")][string]$A1 = "repo",
    [switch]$X2,
    [switch]$LinuxDropIoApic,
    [string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe-fastlog",
    [string]$PkgName = "Sse42HvFastLog",
    [string]$Tag = "fastlog",
    [switch]$SkipBusyCheck
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$edk  = Join-Path $root "edkenv\edk2"
$nasm = Join-Path $root "tools\nasm-3.02"
$make = "C:\Program Files (x86)\Sysprogs\VisualGDB"
$b    = Join-Path $root "bochstest"
$pkgSrc = Join-Path $edk "Sse42Hv"
$pkg    = Join-Path $edk $PkgName

if (-not (Test-Path (Join-Path $Repo "hw/platform/DxeMain.c"))) { throw "missing worktree: $Repo" }
if (-not (Test-Path $pkgSrc)) { throw "missing shared package: $pkgSrc" }
if (-not (Test-Path (Join-Path $Repo "Sse42HvSerialLib\Sse42HvDebugTransport.h"))) {
    throw "worktree does not contain the debug-ring sources: $Repo"
}

# 0) Refuse to build while a rig is running (a build steals emulation time and
#    would silently corrupt another agent's timing conclusions).
if (-not $SkipBusyCheck) {
    $busy = @()
    foreach ($n in @('bochs', 'bochs-logring')) {
        $busy += @(Get-Process -Name $n -ErrorAction SilentlyContinue)
    }
    if ($busy.Count -gt 0) {
        $busy | ForEach-Object { Write-Host ("BUSY {0} pid={1}" -f $_.ProcessName, $_.Id) }
        throw "refusing to build while a rig is running (pass -SkipBusyCheck if coordinated)"
    }
}

# 1) fresh private package copy (read-only source: the shared package)
if (Test-Path $pkg) { Remove-Item -Recurse -Force $pkg }
Copy-Item $pkgSrc $pkg -Recurse

# 2) sync the driver sources from the repo worktree (root files + serial lib)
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
    $synced++
}
# The library's own INF/DSC/headers live one level down; the driver dir got the
# root copies above.  Keep them out of Sse42HvDxe (the library dir is the one
# that is compiled as a library).
Remove-Item (Join-Path $pkg "Sse42HvDxe\Sse42HvSerialLib.*") -Force -ErrorAction SilentlyContinue
Write-Output "synced $synced source files from $Repo"

# 3) re-root the package references Sse42Hv/ -> <PkgName>/ in every text file
$texts = @(Get-ChildItem $pkg -Recurse -File -Include *.inf, *.dsc)
foreach ($f in $texts) {
    $t = [System.IO.File]::ReadAllText($f.FullName)
    if ($t.Contains("Sse42Hv/")) {
        [System.IO.File]::WriteAllText($f.FullName, $t.Replace("Sse42Hv/", "$PkgName/"))
    }
}

# 4) private output dir + the PCDs under test (synced DSC only)
$dsc = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
$txt = [System.IO.File]::ReadAllText($dsc)
$txt = $txt.Replace("OUTPUT_DIRECTORY               = Build/Sse42Hv",
                    "OUTPUT_DIRECTORY               = Build/$PkgName")

$ringVal    = $(if ($Transport -eq "ring") { "1" } else { "0" })
$ringBase   = $(if ($Transport -eq "ring") { "0x3FF00000" } else { "0" })
$debugVal   = $(if ($Logging -eq "noisy") { "0x80080040" } else { "0x80080000" })
$statsVal   = $(if ($Logging -eq "noisy") { "TRUE" } else { "FALSE" })
$x2Val      = $(if ($X2) { "TRUE" } else { "FALSE" })

$txt = [regex]::Replace($txt, "(PcdSse42HvDebugTransport\|)(\d+)", "`${1}$ringVal")
$txt = [regex]::Replace($txt, "(PcdSse42HvDebugRingBase\|)(0x[0-9A-Fa-f]+|\d+)", "`${1}$ringBase")
if ($Logging -ne "repo") {
    # "repo" leaves the checkpoint's own logging untouched (the v32 A/B base
    # arm is 329eaf8 with its committed 0x80000040 and its unconditional CR3
    # trace; that DSC has no ExitStats/HotPathTrace PCDs at all).
    $txt = [regex]::Replace($txt, "(PcdDebugPrintErrorLevel\|)0x[0-9A-Fa-f]+", "`${1}$debugVal")
    $txt = [regex]::Replace($txt, "(PcdFixedDebugPrintErrorLevel\|)0x[0-9A-Fa-f]+", "`${1}$debugVal")
    $txt = [regex]::Replace($txt, "(PcdSse42HvExitStats\|)(TRUE|FALSE)", "`${1}$statsVal")
    $txt = [regex]::Replace($txt, "(PcdSse42HvHotPathTrace\|)(TRUE|FALSE)", "`${1}$statsVal")
}
$txt = [regex]::Replace($txt, "(PcdSse42HvForceX2ApicPlatform\|)(TRUE|FALSE)", "`${1}$x2Val")
$linuxVal = $(if ($X2 -or $LinuxDropIoApic) { "TRUE" } else { "FALSE" })
$txt = [regex]::Replace($txt, "(PcdSse42HvLinuxDropIoApic\|)(TRUE|FALSE)", "`${1}$linuxVal")
if ($A1 -ne "repo" -and $txt -match 'PcdSse42HvVm86OnlyIntrArming\|') {
    $a1Val = $(if ($A1 -eq "on") { "TRUE" } else { "FALSE" })
    $txt = [regex]::Replace($txt, "(PcdSse42HvVm86OnlyIntrArming\|)(TRUE|FALSE)", "`${1}$a1Val")
}
if ($A1 -ne "repo" -and $txt -notmatch 'PcdSse42HvVm86OnlyIntrArming\|') {
    throw "-A1 $A1 requested but this tree has no PcdSse42HvVm86OnlyIntrArming"
}
$txt = [regex]::Replace($txt, "(PcdSse42HvTestTriggerS3\|)(TRUE|FALSE)", '${1}FALSE')
$txt = [regex]::Replace($txt, "(PcdSse42HvKvmCompat\|)(TRUE|FALSE)", '${1}FALSE')
$txt = [regex]::Replace($txt, "(PcdSse42HvHideSse41\|)(TRUE|FALSE)", '${1}FALSE')
$txt = [regex]::Replace($txt, "(PcdSse42HvCpuGateFault\|)(0|1)", '${1}0')

# Guard: the replacement must have produced exactly one value each.
$checks = @("PcdSse42HvDebugTransport|$ringVal", "PcdSse42HvDebugRingBase|$ringBase")
if ($Logging -eq "repo") {
    # this checkpoint's committed level is the A/B base arm's noisy one
    $checks += "PcdDebugPrintErrorLevel|0x80000040"
} else {
    $checks += "PcdDebugPrintErrorLevel|$debugVal"
    $checks += "PcdSse42HvExitStats|$statsVal"
}
foreach ($p in $checks) {
    if (-not $txt.Contains($p)) { throw "DSC PCD patch did not apply: expected '$p'" }
}
[System.IO.File]::WriteAllText($dsc, $txt)
Write-Output ("private DSC: pkg={0} profile={1}/{2}{3} transport={4} ringBase={5} A1={6} debug={7} ExitStats={8} LinuxDropIoApic={9}" -f
              $PkgName, $Transport, $Logging, $(if ($X2) { "/x2" } else { "" }), $ringVal, $ringBase, $A1, $debugVal, $statsVal, $linuxVal)

# 5) environment (same as tools\build_efi.ps1 / build_v33.ps1)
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
$suffix = "$Transport-$Logging" + $(if ($X2) { "-x2" } else { "" })
$logTxt = Join-Path $edk "build_${Tag}_${Target}_${suffix}.txt"
Write-Output "=== building $Target ($suffix) in private package $PkgName ==="
$sw = [Diagnostics.Stopwatch]::StartNew()
Push-Location $edk
cmd /c "python -u BaseTools\Source\Python\build\build.py -p $PkgName\Sse42HvDxe\Sse42HvDxe.dsc -a X64 -t CLANGPDB -b $Target -n 4 > `"$logTxt`" 2>&1"
$rc = $LASTEXITCODE
Pop-Location
$sw.Stop()
Write-Output ("build rc={0} wall={1:N1}s" -f $rc, $sw.Elapsed.TotalSeconds)
$efi = Join-Path $edk "Build\$PkgName\${Target}_CLANGPDB\X64\Sse42HvDxe.efi"
if ($rc -ne 0 -or -not (Test-Path $efi)) {
    Write-Output "BUILD FAILED ($Target/$suffix) rc=$rc - see $logTxt"
    if (Test-Path $logTxt) { Get-Content $logTxt -Tail 60 }
    exit 1
}
if (Test-Path $logTxt) {
    $tail = Get-Content $logTxt -Tail 100
    if (($tail | Select-String -SimpleMatch '- Failed -').Count -gt 0) {
        Write-Output "BUILD FAILED ($Target/$suffix) - '- Failed -' in $logTxt"
        Get-Content $logTxt -Tail 50
        exit 1
    }
    $warn = @(Select-String -Path $logTxt -Pattern 'warning:' -ErrorAction SilentlyContinue)
    Write-Output ("compiler warnings: {0}" -f $warn.Count)
    $warn | Select-Object -First 15 | ForEach-Object { Write-Output ("  " + $_.Line.Trim()) }
}

$dest = Join-Path $b ("Sse42HvDxe_{0}_{1}.efi" -f $Tag, $suffix)
Copy-Item $efi $dest -Force
$h = (Get-FileHash $dest -Algorithm SHA256).Hash
Write-Output ("driver    : {0}  {1:N0} B  sha256={2}" -f $dest, (Get-Item $dest).Length, $h)
exit 0
