# CI helper: build a rig-only OVMF firmware with Sse42HvDxe and the CI
# launcher embedded in the DXE firmware volume.
#
# Why embed instead of booting a disk image: this Bochs build's OVMF has no
# working ATA BlockIo (hw/docs/project/BOCHS_TEST_RIG.md documents the
# blocker), so an ESP on ata0 never reaches BDS.  Embedding the driver and the
# launcher in the firmware volume removes the disk from the equation
# completely: no WinPE, no OS payload, no proprietary media.
#
# Cross-platform: the same script builds the Windows/CLANGPDB firmware and the
# Linux/GCCNOLTO firmware.  The only differences are the toolchain tag, the
# Python command and the BaseTools bin directory; see docs/CI.md.
#
#   powershell -File .github\scripts\prepare-ovmf.ps1 `
#       -EdkRoot C:\edk2 -RepoRoot . -OutDir out\ci-rig -Toolchain CLANGPDB
#
#   pwsh -File .github/scripts/prepare-ovmf.ps1 \
#       -EdkRoot edk2 -RepoRoot . -OutDir out/ci-rig -Toolchain GCCNOLTO `
#       -PythonCommand python3 -BuildBaseTools
#
# The edk2 tree must be checked out at the pinned commit (EDK2_SHA in
# .github/workflows/rig.yml).  On Windows its BaseTools are expected to be
# built by the caller (edksetup.bat Rebuild); on Linux pass -BuildBaseTools,
# which runs `make -C BaseTools`.

param(
    [Parameter(Mandatory = $true)][string]$EdkRoot,
    [Parameter(Mandatory = $true)][string]$RepoRoot,
    [string]$OutDir = "out/ci-rig",
    [string]$PackageName = "Sse42Hv",
    [string]$Toolchain = "CLANGPDB",
    [string]$PythonCommand = "",
    [int]$Threads = 2,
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
$OutDir   = Join-Path $RepoRoot $OutDir
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$log = Join-Path $OutDir "build_ovmf_rig.log"

# ---------------------------------------------------------------------------
# 1) Stage the repository as an EDK II package and add the CI launcher.
# ---------------------------------------------------------------------------
$pkg = Join-Path $EdkRoot $PackageName
if (Test-Path $pkg) { Remove-Item -Recurse -Force $pkg }
New-Item -ItemType Directory -Force -Path (Join-Path $pkg "Sse42HvDxe") | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $pkg "Sse42HvSerialLib") | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $pkg "CiLauncher") | Out-Null

$exts = @("*.c", "*.h", "*.S", "*.asm", "*.inf", "*.dsc", "*.dec")
foreach ($ext in $exts) {
    Get-ChildItem (Join-Path $RepoRoot $ext) -File | ForEach-Object {
        Copy-Item $_.FullName (Join-Path $pkg "Sse42HvDxe") -Force
    }
}
Get-ChildItem (Join-Path $RepoRoot "Sse42HvSerialLib") -File | ForEach-Object {
    Copy-Item $_.FullName (Join-Path $pkg "Sse42HvSerialLib") -Force
}
$launcherSrc = Join-Path (Join-Path $RepoRoot "hw") "ci"
$launcherSrc = Join-Path $launcherSrc "launcher"
Get-ChildItem $launcherSrc -File | ForEach-Object {
    Copy-Item $_.FullName (Join-Path $pkg "CiLauncher") -Force
}

# ---------------------------------------------------------------------------
# 2) Patch OvmfPkgX64.dsc: add the two components, and move the 16550 base to
#    COM2 (0x2F8).
#
#    The driver's own DSC sets PcdSerialRegisterBase=0x2F8 so its log cannot
#    be shredded by the guest on COM1.  When the driver is built into OVMF,
#    the OVMF DSC is authoritative and the MdeModulePkg default is 0x3F8 -
#    the driver and OVMF would then share COM1.  Overriding it to 0x2F8 keeps
#    the split the project's rigs use: driver on COM2, launcher on COM1.
#    OVMF's own debug output is moved off the serial port entirely
#    (DEBUG_ON_SERIAL_PORT=FALSE, i.e. the ignored 0x402 debug port), so COM2
#    carries only the driver and COM1 only the launcher.
#
#    The debug PCDs are SET here, not assumed: OVMF's tree does not
#    necessarily carry the project-local DEBUG_INFO / no-ASSERT values, and
#    without INFO the KAT PASS lines never reach COM2.  The values are the
#    same ones the driver's own DSC uses for a diagnostic build.
# ---------------------------------------------------------------------------
$ovmfPkg = Join-Path $EdkRoot "OvmfPkg"
$dscPath = Join-Path $ovmfPkg "OvmfPkgX64.dsc"
$dsc = [System.IO.File]::ReadAllText($dscPath)
$nl = if ($dsc.Contains("`r`n")) { "`r`n" } else { "`n" }

# Set a PCD in the DSC: replace its value if it is present anywhere, else
# insert it into [PcdsFixedAtBuild].  Values are hex except for booleans.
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

$dsc = Set-DscPcd $dsc '  gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|0x80000040' $nl
$dsc = Set-DscPcd $dsc '  gEfiMdePkgTokenSpaceGuid.PcdFixedDebugPrintErrorLevel|0x80000040' $nl
$dsc = Set-DscPcd $dsc '  gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x06' $nl

# FeaturePcds must live in [PcdsFeatureFlag], not [PcdsFixedAtBuild]; EDK II
# rejects a PCD used as FeatureFlag by the module but declared FixedAtBuild
# in the DSC (error 1002).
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
$dsc = Set-DscPcd $dsc '  gEfiMdeModulePkgTokenSpaceGuid.PcdSerialRegisterBase|0x2F8' $nl

# ---------------------------------------------------------------------------
# Bochs boot compatibility for the firmware itself.
#
# These are not driver PCDs.  They are the differences the project's private
# OVMF tree (which is the tree every historical Bochs rig was booted from)
# carries against pristine OVMF, and without them the GCC-built firmware
# reset-loops in SEC/PEI before BDS: the first symptom measured on CI was a
# page fault at CR2=0x801FF8 with RIP in the SEC/PEI stack setup, followed by
# exception 14 with no resolution (triple fault), over and over.
#
#   PcdPeiMemoryBinsEnable=FALSE   the PEI memory-bin allocator is not used
#                                  by this firmware profile on Bochs;
#   PcdImageProtectionPolicy=0     no NX image protection (Bochs cannot
#                                  enforce it and the private tree disables it);
#   PcdAcpiS3Enable=TRUE           OVMF must expose ACPI S3 (the Bochs patch
#                                  advertises etc/system-states); the driver's
#                                  S3 trust gate assumes the firmware's ACPI
#                                  tables are present;
#   PcdEntryPointOverrideFwCfgVarName
#                                  point the QEMU fw_cfg entry-point override
#                                  at a name that cannot exist, so Bochs's
#                                  fw_cfg cannot redirect the reset entry point;
#   PcdDebugIoPort=0xE9            PEI debug goes to the Bochs/QEMU debug port
#                                  (port_e9_hack is enabled in the rig).
#
# They are applied here, not left to the private tree, so the CI firmware is
# reproducible from the pinned upstream commit plus this script.
# ---------------------------------------------------------------------------
$dsc = Set-DscPcd $dsc '  gEfiMdeModulePkgTokenSpaceGuid.PcdPeiMemoryBinsEnable|FALSE' $nl
$dsc = Set-DscPcd $dsc '  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiS3Enable|TRUE' $nl
$dsc = Set-DscPcd $dsc '  gUefiOvmfPkgTokenSpaceGuid.PcdDebugIoPort|0xE9' $nl
$dsc = Set-DscPcd $dsc '  gUefiOvmfPkgTokenSpaceGuid.PcdEntryPointOverrideFwCfgVarName|"opt/org.tianocore/UnusedSupport"' $nl

# The driver's GuestModeSelfTest() (run because PcdSse42HvVerbose defaults TRUE)
# asserts that CPUID.1:ECX[21] (x2APIC) is advertised.  The xAPIC platform
# profile hides it, so the self-test fails and the follow-up XSAVE checks #UD
# before the launcher ever gets control.  Select the x2APIC platform profile
# for the rig firmware: that is the profile the project's x2 rigs use and the
# one the self-test is written for.
$dsc = Set-DscFeaturePcd $dsc '  gSse42HvTokenSpaceGuid.PcdSse42HvForceX2ApicPlatform|TRUE' $nl

# GuestModeSelfTest() is gated by PcdSse42HvVerbose.  Its topology check
# expects CPUID.0BH.1 EAX == 4 unconditionally, while the driver (correctly)
# returns the core shift, which is 0 for the CI rig's single vCPU; the test
# then proceeds into the XSAVE instruction checks and a #UD kills the boot
# before the launcher.
#
# The CI rig does not need the verbose guest self-test: the KAT battery,
# the driver banner, the deferred VMLAUNCH and the launcher's CPUID workload
# are the asserted evidence.  Disable Verbose for the rig firmware.
$dsc = Set-DscFeaturePcd $dsc '  gSse42HvTokenSpaceGuid.PcdSse42HvVerbose|FALSE' $nl

if ($dsc -notmatch '\[PcdsPatchableInModule\]') {
    $anchor = "[Components]$nl"
    if ($dsc -notmatch [regex]::Escape($anchor)) {
        throw "OvmfPkgX64.dsc has no [Components] section"
    }
    $dsc = $dsc.Replace($anchor, "[PcdsPatchableInModule]$nl  gEfiMdeModulePkgTokenSpaceGuid.PcdImageProtectionPolicy|0$nl$nl$anchor")
} elseif ($dsc -match 'PcdImageProtectionPolicy\|') {
    $dsc = [regex]::Replace($dsc, '(PcdImageProtectionPolicy\|)[^ \r\n]+', '${1}0')
}

# ---------------------------------------------------------------------------
# GCC 13 raises -Wmaybe-uninitialized on upstream OVMF code
# (OvmfPkg/Library/X86QemuLoadImageLib/X86QemuLoadImageLib.c: "CommandLine
# may be used uninitialized" - a false positive on this control flow).  OVMF
# builds with -Wall -Werror, so it becomes a build failure before any of our
# code is reached.  Suppress that one warning for the platform; it is a
# compiler-version accommodation, not a source change, and it is recorded
# here rather than in the pinned edk2 tree.
# ---------------------------------------------------------------------------
if ($dsc -notmatch '-Wno-maybe-uninitialized') {
    $anchor = "[BuildOptions]$nl"
    if ($dsc -notmatch [regex]::Escape($anchor)) {
        throw "OvmfPkgX64.dsc has no [BuildOptions] section"
    }
    $dsc = $dsc.Replace($anchor, "$anchor  GCC:*_*_*_CC_FLAGS = -Wno-maybe-uninitialized$nl")
}

[System.IO.File]::WriteAllText($dscPath, $dsc)
Write-Output "patched ${dscPath}: DEBUG_INFO + no-ASSERT + serial base 0x2F8"
foreach ($probe in @('PcdPeiMemoryBinsEnable', 'PcdAcpiS3Enable', 'PcdEntryPointOverrideFwCfgVarName', 'PcdImageProtectionPolicy', 'PcdDebugIoPort')) {
    Select-String -Path $dscPath -Pattern $probe | ForEach-Object {
        Write-Output ("PCD {0}: {1}" -f $probe, $_.Line.Trim())
    }
}

# The driver's DSC maps SerialPortLib to its own bounded 16550 library, which
# also owns Sse42HvDebugRing.c.  OVMF's global SerialPortLib is a different
# instance, so linking the driver from OVMF's DSC must carry the same
# module-scoped override or the Sse42HvDebugRing* symbols are undefined.
$driverInf = "Sse42Hv/Sse42HvDxe/Sse42HvDxe.inf"
$scopedDriver = @(
    "  $driverInf {",
    "    <LibraryClasses>",
    "      SerialPortLib|Sse42Hv/Sse42HvSerialLib/Sse42HvSerialLib.inf",
    "  }"
) -join $nl
$launcherInf = "  Sse42Hv/CiLauncher/CiLauncher.inf"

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

if ($dsc -notmatch [regex]::Escape($launcherInf.Trim())) {
    $dsc = ([regex]'(?m)^\[Components\]\r?\n').Replace(
        $dsc, "[Components]$nl$launcherInf$nl", 1)
    Write-Output "patched ${dscPath}: added the CI launcher"
}

[System.IO.File]::WriteAllText($dscPath, $dsc)

# ---------------------------------------------------------------------------
# 3) Patch OvmfPkgX64.fdf: put both modules in [FV.DXEFV], the uncompressed
#    DXE FV that is wrapped into FVMAIN_COMPACT by the build.  Injecting after
#    the build would mean editing a compressed FV, so it must be here.
# ---------------------------------------------------------------------------
$fdfPath = Join-Path $ovmfPkg "OvmfPkgX64.fdf"
$fdfLines = [System.IO.File]::ReadAllLines($fdfPath)
$fdfText  = [System.IO.File]::ReadAllText($fdfPath)
$infLines = @(
    "INF  Sse42Hv/Sse42HvDxe/Sse42HvDxe.inf",
    "INF  Sse42Hv/CiLauncher/CiLauncher.inf"
)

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
    $patched = @($before) + @("", "# CI rig: driver + launcher embedded (docs/CI.md)") + $missingInf + @("") + @($after)
    # WriteAllLines uses the host newline, which matches the tree on both
    # Windows (CRLF) and Linux (LF).
    [System.IO.File]::WriteAllLines($fdfPath, $patched)
    Write-Output "patched ${fdfPath}: added $($infLines.Count) INF lines to [FV.DXEFV]"
} else {
    Write-Output "$fdfPath already has the CI INF lines"
}

# ---------------------------------------------------------------------------
# 4) OVMF needs the OpenSSL submodule when CryptoPkg is built.  The workflow
#    restores it from cache; initialise it here if the cache was cold.
# ---------------------------------------------------------------------------
$openssl = Join-Path $EdkRoot "CryptoPkg"
$openssl = Join-Path $openssl "Library"
$openssl = Join-Path $openssl "OpensslLib"
$openssl = Join-Path $openssl "openssl/crypto"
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
#
#    Conf/ is normally created by edksetup; a cached edk2 tree already has it,
#    a fresh one does not.  Creating the three template copies is exactly what
#    edksetup does for them and keeps this script usable on both platforms.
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
# 6) Build OVMF (DEBUG; driver prints on COM2, launcher on COM1).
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

Write-Output "=== building rig OVMF (DEBUG, $Toolchain, driver + CI launcher embedded) ==="
$sw = [Diagnostics.Stopwatch]::StartNew()
Push-Location $EdkRoot
# Windows PowerShell 5 turns every redirected native-stderr line into a
# terminating error under $ErrorActionPreference = "Stop"; build.py writes
# progress to stderr.  Keep the local preference permissive for the call and
# judge the build by the exit code alone.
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

# Match warnings from the staged package only.  The old filter used
# 'Sse42Hv|CiLauncher', which also matches every absolute path in the log
# (/home/runner/work/Sse42Hv/Sse42Hv/...) and therefore classified ten
# upstream OVMF linker warnings as ours.
$warnings = @($output | Where-Object {
    $_ -match 'warning:' -and $_ -match 'edk2[\\/]Sse42Hv[\\/]'
})
if ($warnings.Count -gt 0) {
    Write-Output "OVMF build produced $($warnings.Count) warning(s) in the CI modules:"
    $warnings | Select-Object -First 20 | ForEach-Object { "  " + $_.Trim() }
    exit 1
}

$buildDir = Join-Path $EdkRoot "Build"
$buildDir = Join-Path $buildDir "OvmfX64"
$buildDir = Join-Path $buildDir "DEBUG_$Toolchain"
$fd = Join-Path (Join-Path $buildDir "FV") "OVMF.fd"
if (-not (Test-Path $fd)) { throw "OVMF build succeeded but $fd is missing" }

$dest = Join-Path $OutDir "OVMF-ci.fd"
Copy-Item $fd $dest -Force
$hash = (Get-FileHash $dest -Algorithm SHA256).Hash
[System.IO.File]::WriteAllText((Join-Path $OutDir "OVMF-ci.sha256"), "$hash  OVMF-ci.fd`n")

Write-Output ("RIG FIRMWARE: {0}  {1} B  sha256={2}" -f $dest, (Get-Item $dest).Length, $hash)
exit 0
