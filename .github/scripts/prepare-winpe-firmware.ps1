# CI helper for the Windows-guest (WinPE) arm: build an OVMF firmware with
# Sse42HvDxe embedded in the DXE firmware volume -- and *no* launcher.
#
# Why a separate script instead of prepare-ovmf.ps1:
#
#   * prepare-ovmf.ps1 embeds hw/ci/launcher/CiLauncher.efi, whose whole job
#     is to call ExitBootServices itself and halt.  In this arm the OS loader
#     (winload.efi, started by bootmgfw.efi from the WinPE media) is the thing
#     that must call ExitBootServices; a launcher would take that call away
#     and the Windows guest would never start.  This arm therefore needs the
#     driver embedded and *nothing else* running at ReadyToBoot.
#
#   * The WinPE media is a FAT32 disk (hw/bochs/README.md documents the
#     project's WinPE layout), and the OVMF this project builds for the rig
#     does not produce BlockIo for the emulated PIIX3 IDE controller with
#     modern edk2: OVMF's SATA/IDE path is gated out.  BDS then has no disk to
#     boot and the guest never exists.  The project's private OVMF build had
#     SataControllerDxe restored for exactly this reason
#     (hw/docs/project/WINPE_BOOT_STATE.md section 5); this script applies the
#     same change to the pinned upstream tree at run time instead of vendoring
#     a private DSC.
#
# Everything else is prepare-ovmf.ps1's recipe, unchanged: the same PCD set
# (COM2 serial base 0x2F8, DEBUG_INFO, no ASSERT halt, S3 advertised, the
# Bochs PEI/entry-point accommodations), the same CLANGPDB toolchain, the same
# "stage the repository as the Sse42Hv EDK II package" step.
#
# Licence note: the output firmware contains only BSD-2-Clause-Patent code
# (this repository's driver and edk2's OVMF).  It contains no Microsoft
# payload, so the workflow uploads it as a build artifact.  The WinPE media
# this arm boots is built from the Windows ADK at run time and never leaves
# the runner -- see docs/CI.md, "Windows guest (WinPE) arm".
#
#   pwsh -File .github/scripts/prepare-winpe-firmware.ps1 \
#       -EdkRoot edk2 -RepoRoot . -OutDir out/winpe-firmware \
#       -Toolchain CLANGPDB -PythonCommand python3 -Threads 4
#
# The edk2 tree must be checked out at the pinned commit (EDK2_SHA in
# .github/workflows/winpe.yml).  On Windows its BaseTools are expected to be
# built by the caller; on Linux pass -BuildBaseTools.

param(
    [Parameter(Mandatory = $true)][string]$EdkRoot,
    [Parameter(Mandatory = $true)][string]$RepoRoot,
    [string]$OutDir = "out/winpe-firmware",
    [string]$PackageName = "Sse42Hv",
    [string]$Toolchain = "CLANGPDB",
    [string]$PythonCommand = "",
    [int]$Threads = 4,
    [switch]$BuildBaseTools,
    [switch]$SkipSubmodules
)

$ErrorActionPreference = "Stop"

$OnWindows = ($env:OS -eq "Windows_NT")
if ($PythonCommand -eq "") {
    $PythonCommand = if ($OnWindows) { "python" } else { "python3" }
}
$PathSeparator = [System.IO.Path]::PathSeparator

$EdkRoot  = (Resolve-Path $EdkRoot).Path
$RepoRoot = (Resolve-Path $RepoRoot).Path
$OutDir   = if ([System.IO.Path]::IsPathRooted($OutDir)) { $OutDir } else { Join-Path $RepoRoot $OutDir }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$log = Join-Path $OutDir "build_ovmf_winpe.log"

# ---------------------------------------------------------------------------
# 1) Stage the repository as an EDK II package.  No launcher: see the header.
# ---------------------------------------------------------------------------
$pkg = Join-Path $EdkRoot $PackageName
if (Test-Path $pkg) { Remove-Item -Recurse -Force $pkg }
New-Item -ItemType Directory -Force -Path (Join-Path $pkg "Sse42HvDxe") | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $pkg "Sse42HvSerialLib") | Out-Null

$exts = @("*.c", "*.h", "*.S", "*.asm", "*.inf", "*.dsc", "*.dec")
foreach ($ext in $exts) {
    Get-ChildItem (Join-Path $RepoRoot $ext) -File | ForEach-Object {
        Copy-Item $_.FullName (Join-Path $pkg "Sse42HvDxe") -Force
    }
}
#
# The driver's modules live in the repository's hw/ trees (vmx, emu, cpuid,
# s3, guest, platform, gfx and the AMD-V svm).  EDK II modules are flat and
# Sse42HvDxe.inf lists those files by bare name, so every module tree has to
# be flattened next to the root sources - the same copy build-profiles.ps1 and
# prepare-ovmf.ps1 do.  Without it the build stops at
# "File/directory not found in workspace ... DxeMain.c" (or Svm.c, Vmx.c, ...)
# before the driver (and so any PCD) is compiled at all.  This is the failure
# that made the winpe gate red from the source-tree step 4/4 move until
# a852cc7 (runs 49058613010, 49063240716).
#
$moduleDirs = @("vmx", "emu", "cpuid", "s3", "guest", "platform", "gfx", "svm")
foreach ($moduleDir in $moduleDirs) {
    $moduleSrc = Join-Path (Join-Path $RepoRoot "hw") $moduleDir
    if (-not (Test-Path $moduleSrc)) { throw "missing module source tree: $moduleSrc" }
    Get-ChildItem $moduleSrc -File | ForEach-Object {
        Copy-Item $_.FullName (Join-Path $pkg "Sse42HvDxe") -Force
    }
}
Get-ChildItem (Join-Path $RepoRoot "Sse42HvSerialLib") -File | ForEach-Object {
    Copy-Item $_.FullName (Join-Path $pkg "Sse42HvSerialLib") -Force
}

# Prove the staging is complete before the build: every [Sources] basename in
# the staged INF must exist in the staged module directory.  EDK II reports the
# first missing file two seconds into the build with an INF line number; this
# check reports every missing file by name, and it runs on the staged tree so a
# module tree added later without being listed above fails here, not in OVMF.
$stagedInf  = Join-Path (Join-Path $pkg "Sse42HvDxe") "Sse42HvDxe.inf"
$infText    = [System.IO.File]::ReadAllText($stagedInf)
$inSources  = $false
$missing    = @()
foreach ($line in ($infText -split "`r?`n")) {
    if ($line -match '^\s*\[Sources\]') { $inSources = $true; continue }
    if ($line -match '^\s*\[') { $inSources = $false; continue }
    if (-not $inSources) { continue }
    $file = ($line -replace '#.*$', '').Trim()
    if ($file -eq '') { continue }
    if (-not (Test-Path (Join-Path (Join-Path $pkg "Sse42HvDxe") $file))) { $missing += $file }
}
if ($missing.Count -gt 0) {
    throw ("the staged WinPE package is missing {0} source file(s) named by Sse42HvDxe.inf: {1}" -f $missing.Count, ($missing -join ', '))
}
Write-Output "staged $pkg (driver + serial library, no launcher; all INF sources present)"

# ---------------------------------------------------------------------------
# 2) Patch OvmfPkgX64.dsc: driver component, serial base on COM2, the Bochs
#    accommodations, and SataControllerDxe so BDS can see the WinPE disk.
# ---------------------------------------------------------------------------
$ovmfPkg = Join-Path $EdkRoot "OvmfPkg"
$dscPath = Join-Path $ovmfPkg "OvmfPkgX64.dsc"
$dsc = [System.IO.File]::ReadAllText($dscPath)
$nl = if ($dsc.Contains("`r`n")) { "`r`n" } else { "`n" }

function Set-DscPcd {
    param([string]$Text, [string]$Line, [string]$NewLine)
    $trim  = $Line.Trim()
    $parts = $trim -split '\|', 2
    $name  = $parts[0]
    $value = $parts[1]
    if ($Text -match ([regex]::Escape($name) + '\|')) {
        return [regex]::Replace($Text, '(' + [regex]::Escape($name) + '\|)[^ \r\n]+', '${1}' + $value)
    }
    $anchor = '(?m)^\[PcdsFixedAtBuild\]\r?\n'
    if ($Text -notmatch $anchor) { throw "no [PcdsFixedAtBuild] section to insert $name" }
    return ([regex]$anchor).Replace($Text, "[PcdsFixedAtBuild]$NewLine  $trim$NewLine", 1)
}

function Set-DscFeaturePcd {
    param([string]$Text, [string]$Line, [string]$NewLine)
    $trim  = $Line.Trim()
    $parts = $trim -split '\|', 2
    $name  = $parts[0]
    $value = $parts[1]
    if ($Text -match ([regex]::Escape($name) + '\|')) {
        return [regex]::Replace($Text, '(' + [regex]::Escape($name) + '\|)[^ \r\n]+', '${1}' + $value)
    }
    $anchor = '(?m)^\[PcdsFeatureFlag\]\r?\n'
    if ($Text -notmatch $anchor) { throw "no [PcdsFeatureFlag] section to insert $name" }
    return ([regex]$anchor).Replace($Text, "[PcdsFeatureFlag]$NewLine  $trim$NewLine", 1)
}

# Driver log on COM2 (the guest owns COM1; winload/cmd must not shred it),
# DEBUG_INFO on so the KAT summary and the ExitBootServices line are printed.
# ERROR | the driver's one-shot milestone level (DEBUG_EVENT) | INFO.  The
# milestone bit is what puts `backend: ... SELECTED=`, the KAT summary,
# `initialising VMX` and `launching BSP guest` on COM2; INFO keeps the
# firmware's own probe lines.  See Sse42HvDxe.dsc / hw/platform/Internal.h.
$dsc = Set-DscPcd $dsc '  gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|0x80080040' $nl
$dsc = Set-DscPcd $dsc '  gEfiMdePkgTokenSpaceGuid.PcdFixedDebugPrintErrorLevel|0x80080040' $nl
$dsc = Set-DscPcd $dsc '  gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x06' $nl
$dsc = Set-DscPcd $dsc '  gEfiMdeModulePkgTokenSpaceGuid.PcdSerialRegisterBase|0x2F8' $nl

# The same Bochs-boot accommodations prepare-ovmf.ps1 documents at length:
# without them the CLANGPDB firmware reset-loops in SEC/PEI on Bochs.
$dsc = Set-DscPcd $dsc '  gEfiMdeModulePkgTokenSpaceGuid.PcdPeiMemoryBinsEnable|FALSE' $nl
$dsc = Set-DscPcd $dsc '  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiS3Enable|TRUE' $nl
$dsc = Set-DscPcd $dsc '  gUefiOvmfPkgTokenSpaceGuid.PcdDebugIoPort|0xE9' $nl
$dsc = Set-DscPcd $dsc '  gUefiOvmfPkgTokenSpaceGuid.PcdEntryPointOverrideFwCfgVarName|"opt/org.tianocore/UnusedSupport"' $nl

# The APIC profile for a WINDOWS guest on this hardware is the firmware's own
# xAPIC, i.e. CPUID.1:ECX[21]=0.  Do not select the x2APIC profile here: the
# target platform has no IOMMU (Wolfdale has no VT-d; no DMAR/IVRS), and a
# firmware-enabled x2APIC claim makes the 25H2 HAL require interrupt
# remapping.  Measured on exactly that platform: HAL init bugchecks 0x5C
# (HAL_INITIALIZATION_FAILED) with component "Iommu" before any console can
# paint (hw/docs/project/WIN_IOMMU_5C_FIX.md).
#
# This used to be forced TRUE because the verbose guest self-test asserted
# CPUID.1:ECX[21] unconditionally.  That assertion now follows the platform
# (hw/platform/DxeMain.c: (bit21 != 0) == ApicX2ApicPlatformLocked()), so the xAPIC
# profile passes its own self-test.  XSAVE is advertised independently of the
# APIC profile (Cpuid.c sets CPUID.1:ECX[26] before the x2APIC gate), and the
# XSAVE/OSXSAVE self-test block is not conditional on it, so there is no XSAVE
# dependency on x2APIC to preserve.  The opt-in x2APIC profile remains for the
# Linux rigs (prepare-ovmf.ps1 -Variant x2).
$dsc = Set-DscFeaturePcd $dsc '  gSse42HvTokenSpaceGuid.PcdSse42HvForceX2ApicPlatform|FALSE' $nl

if ($dsc -notmatch '\[PcdsPatchableInModule\]') {
    $anchor = "[Components]$nl"
    if ($dsc -notmatch [regex]::Escape($anchor)) {
        throw "OvmfPkgX64.dsc has no [Components] section"
    }
    $dsc = $dsc.Replace($anchor, "[PcdsPatchableInModule]$nl  gEfiMdeModulePkgTokenSpaceGuid.PcdImageProtectionPolicy|0$nl$nl$anchor")
} elseif ($dsc -match 'PcdImageProtectionPolicy\|') {
    $dsc = [regex]::Replace($dsc, '(PcdImageProtectionPolicy\|)[^ \r\n]+', '${1}0')
}

if ($dsc -notmatch '-Wno-maybe-uninitialized') {
    $anchor = "[BuildOptions]$nl"
    if ($dsc -notmatch [regex]::Escape($anchor)) {
        throw "OvmfPkgX64.dsc has no [BuildOptions] section"
    }
    $dsc = $dsc.Replace($anchor, "$anchor  GCC:*_*_*_CC_FLAGS = -Wno-maybe-uninitialized$nl")
}

# The PIIX3 IDE stack.  This firmware must offer BDS a BlockIo for the WinPE
# disk (ata0-master), otherwise the guest has no boot device and no Windows
# ever starts.  The pinned edk2 carries the stack - SataControllerDxe (which
# binds the emulated PIIX3 IDE controller and produces AtaPassThru) plus
# AtaAtapiPassThru and AtaBusDxe - so normally nothing is added here; the
# script asserts they are present in *both* the DSC and the FDF, because a
# component in the DSC alone is compiled but never put in the firmware volume,
# and the failure mode is a silent "no bootable device".
$ideStack = @(
    "MdeModulePkg/Bus/Pci/SataControllerDxe/SataControllerDxe.inf",
    "MdeModulePkg/Bus/Ata/AtaAtapiPassThru/AtaAtapiPassThru.inf",
    "MdeModulePkg/Bus/Ata/AtaBusDxe/AtaBusDxe.inf"
)
foreach ($inf in $ideStack) {
    if (-not (Test-Path (Join-Path $EdkRoot $inf))) {
        throw "the pinned edk2 tree has no $inf - the WinPE disk would never reach BDS"
    }
    if ($dsc -notmatch [regex]::Escape($inf)) {
        $dsc = ([regex]'(?m)^\[Components\]\r?\n').Replace(
            $dsc, "[Components]$nl  $inf$nl", 1)
        Write-Output "patched ${dscPath}: added $inf (PIIX3 IDE BlockIo)"
    }
}
Write-Output "PIIX3 IDE stack present: $($ideStack.Count) driver(s)"

# The driver's DSC maps SerialPortLib to its own bounded 16550 library, which
# also owns Sse42HvDebugRing.c.  Linking it from OVMF's DSC needs the same
# module-scoped override or the Sse42HvDebugRing* symbols are undefined.
$driverInf = "Sse42Hv/Sse42HvDxe/Sse42HvDxe.inf"
$scopedDriver = @(
    "  $driverInf {",
    "    <LibraryClasses>",
    "      SerialPortLib|Sse42Hv/Sse42HvSerialLib/Sse42HvSerialLib.inf",
    "  }"
) -join $nl

if ($dsc -notmatch 'SerialPortLib\|Sse42Hv/Sse42HvSerialLib') {
    $driverPattern = '(?m)^[ \t]*' + [regex]::Escape($driverInf) + '[ \t]*$'
    if ($dsc -match $driverPattern) {
        $dsc = ([regex]$driverPattern).Replace($dsc, $scopedDriver, 1)
        Write-Output "patched ${dscPath}: scoped SerialPortLib for Sse42HvDxe"
    } else {
        $dsc = ([regex]'(?m)^\[Components\]\r?\n').Replace(
            $dsc, "[Components]$nl$scopedDriver$nl", 1)
        Write-Output "patched ${dscPath}: added Sse42HvDxe with scoped SerialPortLib"
    }
}

[System.IO.File]::WriteAllText($dscPath, $dsc)

# ---------------------------------------------------------------------------
# 3) Patch OvmfPkgX64.fdf: both drivers into [FV.DXEFV] (the uncompressed DXE
#    FV wrapped into FVMAIN_COMPACT by the build).
# ---------------------------------------------------------------------------
$fdfPath = Join-Path $ovmfPkg "OvmfPkgX64.fdf"
$fdfLines = [System.IO.File]::ReadAllLines($fdfPath)
$fdfText  = [System.IO.File]::ReadAllText($fdfPath)
$infLines = @("INF  Sse42Hv/Sse42HvDxe/Sse42HvDxe.inf")
foreach ($inf in $ideStack) {
    if ($fdfText -notmatch [regex]::Escape($inf)) { $infLines += "INF  $inf" }
}

$missingInf = @($infLines | Where-Object { $fdfText -notmatch [regex]::Escape($_) })
if ($missingInf.Count -gt 0) {
    $start = -1
    for ($i = 0; $i -lt $fdfLines.Count; $i++) {
        if ($fdfLines[$i].Trim() -eq "[FV.DXEFV]") { $start = $i; break }
    }
    if ($start -lt 0) { throw "OvmfPkgX64.fdf has no [FV.DXEFV] section" }

    $end = $fdfLines.Count
    for ($i = $start + 1; $i -lt $fdfLines.Count; $i++) {
        if ($fdfLines[$i] -match '^\[FV\.') { $end = $i; break }
    }

    $before = @($fdfLines[0..($end - 1)])
    $after  = if ($end -lt $fdfLines.Count) { @($fdfLines[$end..($fdfLines.Count - 1)]) } else { @() }
    $patched = @($before) + @("", "# WinPE arm: driver + PIIX3 IDE BlockIo (docs/CI.md)") + $missingInf + @("") + @($after)
    [System.IO.File]::WriteAllLines($fdfPath, $patched)
    Write-Output "patched ${fdfPath}: added $($missingInf.Count) INF lines to [FV.DXEFV]"
} else {
    Write-Output "$fdfPath already has the WinPE arm INF lines"
}

# ---------------------------------------------------------------------------
# 4) Submodule the package parse needs (OpenSSL is in CryptoPkg's DSC).
# ---------------------------------------------------------------------------
$openssl = Join-Path $EdkRoot "CryptoPkg/Library/OpensslLib/openssl/crypto"
if (-not (Test-Path $openssl)) {
    if ($SkipSubmodules) {
        throw "OpenSSL submodule missing at $openssl and -SkipSubmodules was passed"
    }
    Write-Output "initialising CryptoPkg/Library/OpensslLib/openssl submodule"
    git -C $EdkRoot submodule update --init --depth 1 CryptoPkg/Library/OpensslLib/openssl
    if ($LASTEXITCODE -ne 0) { throw "git submodule update failed" }
    if (-not (Test-Path $openssl)) { throw "OpenSSL submodule still missing at $openssl" }
}

# ---------------------------------------------------------------------------
# 5) Toolchain environment.
# ---------------------------------------------------------------------------
$baseTools = Join-Path $EdkRoot "BaseTools"
$confPath  = Join-Path $EdkRoot "Conf"
$env:WORKSPACE       = $EdkRoot
$env:EDK_TOOLS_PATH  = $baseTools
$env:BASE_TOOLS_PATH = $baseTools
$env:CONF_PATH       = $confPath
$env:PYTHON_COMMAND  = $PythonCommand
$env:PYTHONPATH      = Join-Path $baseTools "Source/Python"
$env:EDK_NO_MP       = "1"

if ($BuildBaseTools) {
    if ($OnWindows) {
        Push-Location $EdkRoot
        cmd /c "edksetup.bat Rebuild"
        $rc = $LASTEXITCODE
        Pop-Location
    } else {
        Push-Location $baseTools
        & make -j $Threads
        $rc = $LASTEXITCODE
        Pop-Location
        if ($rc -eq 0) {
            New-Item -ItemType Directory -Force -Path $confPath | Out-Null
            foreach ($pair in @(
                @("target.template", "target.txt"),
                @("tools_def.template", "tools_def.txt"),
                @("build_rule.template", "build_rule.txt")
            )) {
                $src = Join-Path (Join-Path $baseTools "Conf") $pair[0]
                $dst = Join-Path $confPath $pair[1]
                if (-not (Test-Path $dst)) { Copy-Item $src $dst -Force }
            }
        }
    }
    if ($rc -ne 0) { throw "BaseTools build failed (rc=$rc)" }
}

if (-not (Test-Path (Join-Path $confPath "tools_def.txt"))) {
    throw "Conf/tools_def.txt is missing; build BaseTools first (-BuildBaseTools) or run edksetup"
}

$binPath = if ($OnWindows) {
    @(
        (Join-Path $baseTools "Bin/Win32"),
        (Join-Path $baseTools "BinWrappers/WindowsLike"),
        $(if ($env:LLVM_ROOT) { $env:LLVM_ROOT } else { "C:\Program Files\LLVM\bin" }),
        $env:PATH
    ) -join $PathSeparator
} else {
    @(
        (Join-Path $baseTools "BinWrappers/PosixLike"),
        $env:PATH
    ) -join $PathSeparator
}
$env:PATH = $binPath

# ---------------------------------------------------------------------------
# 6) Build OVMF (DEBUG).
# ---------------------------------------------------------------------------
$buildScript = Join-Path $baseTools "Source/Python/build/build.py"
$buildArgs = @(
    "-u", $buildScript,
    "-p", $dscPath,
    "-a", "X64",
    "-t", $Toolchain,
    "-b", "DEBUG",
    "-D", "DEBUG_ON_SERIAL_PORT=FALSE",
    "-D", "NETWORK_TLS_ENABLE=FALSE",
    "-D", "SECURE_BOOT_ENABLE=FALSE",
    "-D", "TPM_ENABLE=FALSE",
    "-D", "SMM_REQUIRE=FALSE",
    "-n", "$Threads"
)

Write-Output "=== building WinPE-arm OVMF (DEBUG, $Toolchain, driver + IDE BlockIo) ==="
$sw = [Diagnostics.Stopwatch]::StartNew()
Push-Location $EdkRoot
$savedEap = $ErrorActionPreference
$ErrorActionPreference = "Continue"
$output = & $PythonCommand @buildArgs 2>&1
$rc = $LASTEXITCODE
$ErrorActionPreference = $savedEap
Pop-Location
$sw.Stop()
$output | Set-Content -Path $log -Encoding utf8
Write-Output ("OVMF build rc={0} wall={1:N1}s log={2}" -f $rc, $sw.Elapsed.TotalSeconds, $log)

if ($rc -ne 0) {
    Write-Output "--- last 60 OVMF log lines ---"
    Get-Content $log -Tail 60
    exit 1
}

$warnings = @($output | Where-Object {
    $_ -match 'warning:' -and $_ -match 'edk2[\\/]Sse42Hv[\\/]'
})
if ($warnings.Count -gt 0) {
    Write-Output "OVMF build produced $($warnings.Count) warning(s) in the staged driver:"
    $warnings | Select-Object -First 20 | ForEach-Object { "  " + $_.Trim() }
    exit 1
}

$fd = Join-Path $EdkRoot "Build/OvmfX64/DEBUG_$Toolchain/FV/OVMF.fd"
if (-not (Test-Path $fd)) { throw "OVMF build succeeded but $fd is missing" }

$dest = Join-Path $OutDir "OVMF-winpe.fd"
Copy-Item $fd $dest -Force
$hash = (Get-FileHash $dest -Algorithm SHA256).Hash
[System.IO.File]::WriteAllText((Join-Path $OutDir "OVMF-winpe.sha256"), "$hash  OVMF-winpe.fd`n")

Write-Output ("WINPE FIRMWARE: {0}  {1} B  sha256={2}" -f $dest, (Get-Item $dest).Length, $hash)
exit 0
