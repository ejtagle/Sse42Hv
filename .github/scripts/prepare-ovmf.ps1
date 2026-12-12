# CI helper: build a rig-only OVMF firmware with Sse42HvDxe and one CI-only
# launcher embedded in the DXE firmware volume.
#
# Why embed instead of booting a disk image: this Bochs build's OVMF has no
# working ATA BlockIo (hw/docs/project/BOCHS_TEST_RIG.md documents the
# blocker), so an ESP on ata0 never reaches BDS.  Embedding the modules in the
# firmware volume removes the disk from the equation completely: no WinPE, no
# OS payload, no proprietary media.
#
# Cross-platform: the same script builds the Windows/CLANGPDB firmware and the
# Linux/CLANGPDB firmware.  The only differences are the Python command and the
# BaseTools bin directory; see docs/CI.md.
#
#   powershell -File .github\scripts\prepare-ovmf.ps1 `
#       -EdkRoot C:\edk2 -RepoRoot . -OutDir out\ci-rig -Variant launcher
#
#   pwsh -File .github/scripts/prepare-ovmf.ps1 \
#       -EdkRoot edk2 -RepoRoot . -OutDir out/ci-rig -Variant linux `
#       -PythonCommand python3 -Threads 4
#
# Variants (docs/CI.md):
#   launcher : the original rig. x2APIC platform profile, CiLauncher on COM1.
#              Boots no OS; proves the driver entry path + deferred VMLAUNCH.
#   linux    : xAPIC platform profile with S3 armed (the local s3test profile's
#              PCDs), harness/SelfTest instead of CiLauncher.  Boots the Linux
#              guest from a BX_LOADFILE container; used by the 2-CPU and S3
#              arms.
#   x2       : x2APIC platform profile + LinuxDropIoApic, harness/SelfTest.
#              Used by the x2APIC Linux arm.
#   s3launcher : xAPIC, S3 armed, CiLauncher built with the test-only S3 block
#              (CI_LAUNCHER_S3): the launcher publishes its OWN FACS waking
#              vector and writes SLP_TYP=S3|SLP_EN.  The PI S3 stack is kept, so
#              the resume runs OVMF's boot script and the driver's
#              EFI_BOOT_SCRIPT_DISPATCH_OPCODE entry (S3VmxReArm).
#   s3legacy : the same guest, but the firmware is built WITHOUT
#              S3SaveStateDxe, i.e. with no EFI_S3_SAVE_STATE_PROTOCOL.  That is
#              the production condition on the legacy-BIOS board, and it makes
#              the driver take the FACS wake-chain branch; the rig-only port
#              channel (PcdSse42HvS3WakeChainPorts) is on so Bochs restarts at
#              the stub the driver published.
#   linuxlegacy : the `linux` platform shape with PcdSse42HvS3ForceWakeChain=TRUE.
#              The AMD-V S3 path owns the FACS wake chain and has no PI
#              boot-script re-arm (hw/svm/SvmS3.c), so the AMD Linux S3 arm runs
#              this firmware; the same firmware on a Penryn (core2_penryn_t9600)
#              is the Intel control for that arm.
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
    [ValidateSet("launcher", "linux", "x2", "diag", "s3launcher", "s3legacy", "amd", "linuxlegacy")]
    [string]$Variant = "launcher",
    [string]$Toolchain = "CLANGPDB",
    [string]$PythonCommand = "",
    [int]$Threads = 2,
    [switch]$BuildBaseTools,
    [switch]$SkipSubmodules,
    #
    # AMD-V evidence build: run the M1..M3c self-test cascade from the AMD gate
    # before installing the backend (see docs/SVM_DESIGN.md).  Off in every rig
    # profile by default - the shipped image always carries both back-ends, but
    # a normal boot does not re-prove the emulator.  -SvmLaunch is the old name
    # of this switch and still works.
    #
    [switch]$SvmSelftest,
    [switch]$SvmLaunch,
    #
    # AMD two-model arm: build the CI loader with CI_LAUNCHER_VV_CASCADE=1, the
    # test-only block that plays the OS's INIT-SIPI sequence against the parked
    # APs and asserts the VV scan/cache tiers (docs/SVM_AP_CASCADE.md).  It is
    # only meaningful on an AMD CPU model; the Intel arms never pass it.
    #
    [switch]$LauncherVvCascade,
    #
    # Build the driver with the DIAGNOSTIC PCD set (PcdDebugPropertyMask=0x7,
    # ERROR|INFO printing, ExitStats/HotPathTrace/ExitDiag, and
    # -DSSE42HV_DEBUG_CHECKS=1) while keeping every platform PCD of the
    # launcher variant.  The kat-profiles CI job builds one firmware with and
    # one without this switch and fails if the KAT pass/fail sets differ: a
    # test that changes outcome with a build flag is a defect, not a footnote.
    #
    [switch]$DiagProfile,
    # Diagnostic builds only: route the firmware's own DEBUG output (DxeCore's
    # load/dispatch messages, BDS, SMM) to the serial port and raise the print
    # mask to include DEBUG_LOAD/DEBUG_DISPATCH.  The shipped rig variants keep
    # the default (0x80000040, no firmware debug on the wire) because the
    # driver's COM2 log is what the assertions parse; this switch exists so a
    # loader that never dispatches can be diagnosed.  See docs/CI.md.
    [switch]$DebugOnSerialPort,
    [string]$DebugPrintErrorLevel = "0x800000C6"
)

$ErrorActionPreference = "Stop"
#
# PcdSse42HvS3WakeChain is the master switch the S3 code refuses on; the
# platform DSC pins it FALSE and every rig variant but `linuxlegacy` keeps it.
#
$S3WakeChain = $false

$OnWindows = ($env:OS -eq "Windows_NT")
if ($PythonCommand -eq "") {
    $PythonCommand = if ($OnWindows) { "python" } else { "python3" }
}
$PathSeparator = [System.IO.Path]::PathSeparator

$EdkRoot  = (Resolve-Path $EdkRoot).Path
$RepoRoot = (Resolve-Path $RepoRoot).Path
$OutDir   = Join-Path $RepoRoot $OutDir
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$log = Join-Path $OutDir "build_ovmf_rig_$Variant.log"

# ---------------------------------------------------------------------------
# Variant table.  Every value here is asserted against the built AutoGen.h
# after the build, because a cached edk2 Build/ tree that is keyed only by the
# upstream commit can otherwise silently reuse the previous variant's PCD
# values (that is how a PCD change once had no effect at all).
# ---------------------------------------------------------------------------
switch ($Variant) {
    "launcher" {
        $ForceX2Apic        = $true
        $LinuxDropIoApic    = $false
        $S3Enable           = $false
        $S3TestArm          = $false
        $S3WakeChainPorts   = $false
        $Verbose            = $null       # leave the DEC default (TRUE)
        $LoaderInf          = "Sse42Hv/CiLauncher/CiLauncher.inf"
        $LoaderStage        = "CiLauncher"
    }
    "amd" {
        # The two-model arm's firmware: the launcher variant with the test-only
        # VV cascade payload (CI_LAUNCHER_VV_CASCADE=1).  The driver is the same
        # one image the `launcher` variant embeds; the block skips itself on a
        # non-AMD CPU (CiVvIsAmd), so the SAME firmware boots on both models.
        $ForceX2Apic        = $true
        $LinuxDropIoApic    = $false
        $S3Enable           = $false
        $S3TestArm          = $false
        $S3WakeChainPorts   = $false
        $Verbose            = $null
        $LoaderInf          = "Sse42Hv/CiLauncher/CiLauncher.inf"
        $LoaderStage        = "CiLauncher"
        $LauncherVvCascade  = $true
    }
    "linux" {
        $ForceX2Apic        = $false
        $LinuxDropIoApic    = $true
        $S3Enable           = $true
        $S3TestArm          = $true
        $S3WakeChainPorts   = $true
        # The verbose guest self-test asserts CPUID.1:ECX[21] (x2APIC), which
        # the xAPIC profile deliberately hides.  The private xAPIC rigs run
        # with this PCD FALSE for the same reason; the x2APIC variants keep it
        # on and assert the self-test line.
        $Verbose            = $false
        $LoaderInf          = "Sse42Hv/SelfTest/SelfTest.inf"
        $LoaderStage        = "SelfTest"
    }
    "x2" {
        $ForceX2Apic        = $true
        $LinuxDropIoApic    = $true
        $S3Enable           = $false
        $S3TestArm          = $false
        $S3WakeChainPorts   = $false
        $Verbose            = $false
        $LoaderInf          = "Sse42Hv/SelfTest/SelfTest.inf"
        $LoaderStage        = "SelfTest"
    }
    "diag" {
        # Same platform shape as the launcher variant, but the driver is built
        # with the diagnostic PCD set.  The kat-profiles gate runs this
        # firmware and the launcher firmware and compares every KAT label.
        $ForceX2Apic        = $true
        $LinuxDropIoApic    = $false
        $S3Enable           = $false
        $S3TestArm          = $false
        $S3WakeChainPorts   = $false
        $Verbose            = $null
        $LoaderInf          = "Sse42Hv/CiLauncher/CiLauncher.inf"
        $LoaderStage        = "CiLauncher"
        $DiagProfile        = $true
    }
    "linuxlegacy" {
        # The AMD-V S3 arm: the `linux` platform shape (xAPIC, S3 armed, the
        # wake-chain port channel) with PcdSse42HvS3WakeChain=TRUE.  The
        # AMD backend has no PI boot-script re-arm - SvmS3.c rebuilds SVM from
        # the reset state at the FACS wake chain - so this is the only firmware
        # on which the SVM S3 cycle can run.  On a Penryn the same firmware is
        # the Intel control: one firmware, two back-ends.
        #
        # PcdSse42HvS3WakeChain, not only the port channel and the FORCE: the
        # platform DSC pins it FALSE, and S3Resume.c refuses the whole wake
        # chain on it ("S3: wake chain DISABLED by PcdSse42HvS3WakeChain - S3
        # stays REFUSED").  Measured on the AMD S3 arm's own firmware: with
        # only the two PCDs this block used to set, the arm disarmed itself at
        # driver entry and no SLP_EN trap, FACS stash or SVM re-arm ever ran.
        $ForceX2Apic        = $false
        $LinuxDropIoApic    = $true
        $S3Enable           = $true
        $S3TestArm          = $true
        $S3WakeChain        = $true
        $S3WakeChainPorts   = $true
        $S3ForceWakeChain   = $true
        $Verbose            = $false
        $LoaderInf          = "Sse42Hv/SelfTest/SelfTest.inf"
        $LoaderStage        = "SelfTest"
    }
    "s3launcher" {
        # The S3 cycle with the PI boot-script dispatch resume.  xAPIC: the
        # launcher/verbose self-test assert the xAPIC profile, and S3 needs no
        # x2APIC.  PcdAcpiS3Enable is TRUE for every variant already.
        $ForceX2Apic        = $false
        $LinuxDropIoApic    = $false
        $S3Enable           = $true
        $S3TestArm          = $true
        $S3WakeChainPorts   = $false
        $Verbose            = $false
        $LoaderInf          = "Sse42Hv/CiLauncher/CiLauncher.inf"
        $LoaderStage        = "CiLauncher"
        $LauncherS3         = $true
        $LauncherS3Mode32   = $true
    }
    "s3legacy" {
        # The S3 cycle with the FACS wake-chain resume.  OVMF still carries its
        # PI S3 modules (removing S3SaveStateDxe breaks QemuFwCfgS3Dxe, which
        # looks the protocol up at EndOfDxe), so the driver is told - by a
        # rig-only PCD that defaults FALSE in every shipped build - to treat
        # this firmware as one with no PI S3 stack.  That is the legacy-BIOS
        # condition the VT-x board really has.  The private port channel is the
        # emulator's substitute for the chipset reading the FACS waking vector.
        $ForceX2Apic        = $false
        $LinuxDropIoApic    = $false
        $S3Enable           = $true
        $S3TestArm          = $true
        $S3WakeChain        = $true
        $S3WakeChainPorts   = $true
        $S3ForceWakeChain   = $true
        $Verbose            = $false
        $LoaderInf          = "Sse42Hv/CiLauncher/CiLauncher.inf"
        $LoaderStage        = "CiLauncher"
        $LauncherS3         = $true
        $LauncherS3Mode32   = $false
    }
}

Write-Output "=== variant $Variant : x2=$ForceX2Apic linuxDropIoApic=$LinuxDropIoApic s3=$S3Enable/$S3TestArm/$S3WakeChainPorts verbose=$(if ($null -eq $Verbose) { 'default' } else { $Verbose }) loader=$LoaderStage ==="

# ---------------------------------------------------------------------------
# 1) Stage the repository as an EDK II package, plus the CI-only loader.
#    The driver sources live in Sse42Hv/Sse42HvDxe (so VmxAsmAbi.h and every
#    other root source are found next to the INF); the loader sources are
#    staged into their own module directory.  SelfTest needs VmxAsmAbi.h for
#    BootProtocolAsm.S, so it is copied next to it.
# ---------------------------------------------------------------------------
$pkg = Join-Path $EdkRoot $PackageName
if (Test-Path $pkg) { Remove-Item -Recurse -Force $pkg }
New-Item -ItemType Directory -Force -Path (Join-Path $pkg "Sse42HvDxe") | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $pkg "Sse42HvSerialLib") | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $pkg "CiLauncher") | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $pkg "SelfTest") | Out-Null

$exts = @("*.c", "*.h", "*.S", "*.asm", "*.inf", "*.dsc", "*.dec")
foreach ($ext in $exts) {
    Get-ChildItem (Join-Path $RepoRoot $ext) -File | ForEach-Object {
        Copy-Item $_.FullName (Join-Path $pkg "Sse42HvDxe") -Force
    }
}
#
# The AMD-V backend lives in the repository's hw/svm/ tree (the task's layout),
# but EDK II modules are flat: stage its files next to the root sources.  The
# INF lists them by bare name, so a build without this copy fails loudly.
#
$svmSrc = Join-Path (Join-Path $RepoRoot "hw") "svm"
if (Test-Path $svmSrc) {
    Get-ChildItem $svmSrc -File | ForEach-Object {
        Copy-Item $_.FullName (Join-Path $pkg "Sse42HvDxe") -Force
    }
}
if ($SvmSelftest -or $SvmLaunch) {
    $driverFlags = Join-Path (Join-Path $pkg "Sse42HvDxe") "SvmBuildFlags.h"
    $flags = [System.IO.File]::ReadAllText($driverFlags)
    $flags = $flags.Replace("#define SSE42HV_SVM_SELFTEST 0", "#define SSE42HV_SVM_SELFTEST 1")
    [System.IO.File]::WriteAllText($driverFlags, $flags)
    Write-Output "AMD-V evidence build: SSE42HV_SVM_SELFTEST=1 (M1..M3c run before install)"
}
Get-ChildItem (Join-Path $RepoRoot "Sse42HvSerialLib") -File | ForEach-Object {
    Copy-Item $_.FullName (Join-Path $pkg "Sse42HvSerialLib") -Force
}
$launcherSrc = Join-Path (Join-Path (Join-Path $RepoRoot "hw") "ci") "launcher"
Get-ChildItem $launcherSrc -File | ForEach-Object {
    Copy-Item $_.FullName (Join-Path $pkg "CiLauncher") -Force
}
if ($LauncherS3) {
    #
    # CI_LAUNCHER_S3 is a test-only block (default 0 in the committed image):
    # the launcher publishes its own FACS waking vector and writes
    # SLP_TYP=S3|SLP_EN.  CI_LAUNCHER_S3_32 selects the 32-bit protected-mode
    # blob, the form OVMF enters when X_FIRMWARE_WAKING_VECTOR is non-zero.
    # Pass them through the STAGED INF's [BuildOptions], so the committed module
    # stays at its defaults and no global flag leaks into other modules.
    #
    $launcherDefs = "-DCI_LAUNCHER_S3=1"
    if ($LauncherS3Mode32) { $launcherDefs += " -DCI_LAUNCHER_S3_32=1" }
    $launcherInf = Join-Path (Join-Path $pkg "CiLauncher") "CiLauncher.inf"
    $launcherText = [System.IO.File]::ReadAllText($launcherInf)
    if ($launcherText -notmatch 'CI_LAUNCHER_S3') {
        $launcherText = $launcherText.TrimEnd() + "`n`n[BuildOptions]`n  CLANGPDB:*_*_X64_CC_FLAGS = $launcherDefs`n  GCC:*_*_X64_CC_FLAGS = $launcherDefs`n"
        [System.IO.File]::WriteAllText($launcherInf, $launcherText)
    }
    Write-Output "S3 launcher build: $launcherDefs (guest publishes its FACS vector and suspends)"
}
if ($LauncherVvCascade) {
    #
    # The AMD two-model arm's payload: the test-only VV cascade block.  It is a
    # compile-time mode inside CiLauncher.c (CI_LAUNCHER_VV_CASCADE, default 0),
    # so pass it through the STAGED INF the same way the S3 mode is passed, and
    # append to an existing [BuildOptions] line instead of adding a second one.
    #
    $launcherInf = Join-Path (Join-Path $pkg "CiLauncher") "CiLauncher.inf"
    $launcherText = [System.IO.File]::ReadAllText($launcherInf)
    if ($launcherText -match 'CLANGPDB:\*_\*_X64_CC_FLAGS') {
        $launcherText = [regex]::Replace($launcherText,
            '(?m)^(\s*CLANGPDB:\*_\*_X64_CC_FLAGS\s*=\s*)(.*)$',
            '${1}${2} -DCI_LAUNCHER_VV_CASCADE=1')
        $launcherText = [regex]::Replace($launcherText,
            '(?m)^(\s*GCC:\*_\*_X64_CC_FLAGS\s*=\s*)(.*)$',
            '${1}${2} -DCI_LAUNCHER_VV_CASCADE=1')
    } else {
        $launcherText = $launcherText.TrimEnd() + "`n`n[BuildOptions]`n  CLANGPDB:*_*_X64_CC_FLAGS = -DCI_LAUNCHER_VV_CASCADE=1`n  GCC:*_*_X64_CC_FLAGS = -DCI_LAUNCHER_VV_CASCADE=1`n"
    }
    [System.IO.File]::WriteAllText($launcherInf, $launcherText)
    Write-Output "VV cascade launcher build: -DCI_LAUNCHER_VV_CASCADE=1"
}
$selfTestSrc = Join-Path $RepoRoot "harness"
foreach ($name in @("SelfTest.c", "SelfTest.inf", "BootProtocolAsm.S")) {
    Copy-Item (Join-Path $selfTestSrc $name) (Join-Path $pkg "SelfTest") -Force
}
Copy-Item (Join-Path $RepoRoot "VmxAsmAbi.h") (Join-Path $pkg "SelfTest") -Force

# ---------------------------------------------------------------------------
# 2) Copy the pristine platform DSC/FDF to rig-private names and patch the
#    copies.  A copy per invocation means no PCD or INF line can leak from the
#    previous variant into this one.
#
#    OvmfPkgX64.dsc changes:
#      * driver + loader components, and move the 16550 base to COM2 (0x2F8);
#      * OVMF's debug PCDs asserted (INFO enabled, DEBUG_PRINT+CODE, no ASSERT
#        halt) so the KAT PASS lines reach COM2;
#      * the Bochs boot-compatibility PCDs the private tree used (PEI memory
#        bins off, ACPI S3 on, debug port 0xE9, fw_cfg entry-point override off);
#      * the variant's Sse42Hv PCDs.
# ---------------------------------------------------------------------------
$ovmfPkg  = Join-Path $EdkRoot "OvmfPkg"
$dscPath  = Join-Path $ovmfPkg "OvmfPkgX64-ci.dsc"
$fdfPath  = Join-Path $ovmfPkg "OvmfPkgX64-ci.fdf"
Copy-Item (Join-Path $ovmfPkg "OvmfPkgX64.dsc") $dscPath -Force
Copy-Item (Join-Path $ovmfPkg "OvmfPkgX64.fdf") $fdfPath -Force

$dsc = [System.IO.File]::ReadAllText($dscPath)
$nl = if ($dsc.Contains("`r`n")) { "`r`n" } else { "`n" }

$dsc = [regex]::Replace($dsc, '(?m)^(\s*FLASH_DEFINITION\s*=\s*)\S+',
    '${1}OvmfPkg/OvmfPkgX64-ci.fdf')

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

$errorLevel = if ($DebugOnSerialPort) { $DebugPrintErrorLevel } else { '0x80000040' }
$debugMask  = if ($DiagProfile) { '0x07' } else { '0x06' }
$dsc = Set-DscPcd $dsc "  gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|$errorLevel" $nl
$dsc = Set-DscPcd $dsc "  gEfiMdePkgTokenSpaceGuid.PcdFixedDebugPrintErrorLevel|$errorLevel" $nl
$dsc = Set-DscPcd $dsc "  gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|$debugMask" $nl
if ($DiagProfile) {
    # Mirror tools\build_hw.ps1 -Profile diag exactly: ExitStats + HotPathTrace
    # + ExitDiag on, and SSE42HV_DEBUG_CHECKS=1 for the driver.  The gate is
    # the comparison of this firmware's KAT labels with the launcher's, so a
    # missing switch here shows up as a differing result set rather than as a
    # silently weaker test.
    $dsc = Set-DscFeaturePcd $dsc '  gSse42HvTokenSpaceGuid.PcdSse42HvExitStats|TRUE' $nl
    $dsc = Set-DscFeaturePcd $dsc '  gSse42HvTokenSpaceGuid.PcdSse42HvHotPathTrace|TRUE' $nl
    $dsc = Set-DscFeaturePcd $dsc '  gSse42HvTokenSpaceGuid.PcdSse42HvExitDiag|TRUE' $nl
    $anchor = "[BuildOptions]$nl"
    if ($dsc -notmatch [regex]::Escape($anchor)) {
        throw "OvmfPkgX64.dsc has no [BuildOptions] section"
    }
    if ($dsc -notmatch 'SSE42HV_DEBUG_CHECKS') {
        $dsc = $dsc.Replace($anchor, "$anchor  CLANGPDB:*_*_X64_CC_FLAGS = -DSSE42HV_DEBUG_CHECKS=1$nl")
    }
}
$dsc = Set-DscPcd $dsc '  gEfiMdeModulePkgTokenSpaceGuid.PcdSerialRegisterBase|0x2F8' $nl

$dsc = Set-DscPcd $dsc '  gEfiMdeModulePkgTokenSpaceGuid.PcdPeiMemoryBinsEnable|FALSE' $nl
$dsc = Set-DscPcd $dsc '  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiS3Enable|TRUE' $nl
$dsc = Set-DscPcd $dsc '  gUefiOvmfPkgTokenSpaceGuid.PcdDebugIoPort|0xE9' $nl
$dsc = Set-DscPcd $dsc '  gUefiOvmfPkgTokenSpaceGuid.PcdEntryPointOverrideFwCfgVarName|"opt/org.tianocore/UnusedSupport"' $nl

# Variant PCDs.  The launcher variant keeps the x2APIC platform profile the
# rig has always used (its verbose self-test asserts x2APIC in CPUID).
$dsc = Set-DscFeaturePcd $dsc ("  gSse42HvTokenSpaceGuid.PcdSse42HvForceX2ApicPlatform|" + $(if ($ForceX2Apic) { "TRUE" } else { "FALSE" })) $nl
$dsc = Set-DscFeaturePcd $dsc ("  gSse42HvTokenSpaceGuid.PcdSse42HvLinuxDropIoApic|" + $(if ($LinuxDropIoApic) { "TRUE" } else { "FALSE" })) $nl
$dsc = Set-DscFeaturePcd $dsc ("  gSse42HvTokenSpaceGuid.PcdSse42HvS3Enable|" + $(if ($S3Enable) { "TRUE" } else { "FALSE" })) $nl
$dsc = Set-DscFeaturePcd $dsc ("  gSse42HvTokenSpaceGuid.PcdSse42HvS3TestArm|" + $(if ($S3TestArm) { "TRUE" } else { "FALSE" })) $nl
$dsc = Set-DscFeaturePcd $dsc ("  gSse42HvTokenSpaceGuid.PcdSse42HvS3WakeChain|" + $(if ($S3WakeChain) { "TRUE" } else { "FALSE" })) $nl
$dsc = Set-DscFeaturePcd $dsc ("  gSse42HvTokenSpaceGuid.PcdSse42HvS3WakeChainPorts|" + $(if ($S3WakeChainPorts) { "TRUE" } else { "FALSE" })) $nl
$dsc = Set-DscFeaturePcd $dsc ("  gSse42HvTokenSpaceGuid.PcdSse42HvS3ForceWakeChain|" + $(if ($S3ForceWakeChain) { "TRUE" } else { "FALSE" })) $nl
if ($null -ne $Verbose) {
    $dsc = Set-DscFeaturePcd $dsc ("  gSse42HvTokenSpaceGuid.PcdSse42HvVerbose|" + $(if ($Verbose) { "TRUE" } else { "FALSE" })) $nl
}

# Bounded post-ExitBootServices handoff trace (Internal.h /
# VmxExitArmPostBootTrace).  Off in a shipped image, on in the Linux rig
# variants: the arms exist to find out where an OS loader stops, and "the guest
# printed nothing" is not an answer.  The launcher arm keeps it off so its log
# stays line-comparable with the historical runs.
$ExitDiag = ($Variant -notin @("launcher", "amd"))
$dsc = Set-DscFeaturePcd $dsc ("  gSse42HvTokenSpaceGuid.PcdSse42HvExitDiag|" + $(if ($ExitDiag) { "TRUE" } else { "FALSE" })) $nl

if ($dsc -notmatch '\[PcdsPatchableInModule\]') {
    $anchor = "[Components]$nl"
    if ($dsc -notmatch [regex]::Escape($anchor)) {
        throw "OvmfPkgX64.dsc has no [Components] section"
    }
    $dsc = $dsc.Replace($anchor, "[PcdsPatchableInModule]$nl  gEfiMdeModulePkgTokenSpaceGuid.PcdImageProtectionPolicy|0$nl$nl$anchor")
} elseif ($dsc -match 'PcdImageProtectionPolicy\|') {
    $dsc = [regex]::Replace($dsc, '(PcdImageProtectionPolicy\|)[^ \r\n]+', '${1}0')
}

# GCC 13 raises -Wmaybe-uninitialized on upstream OVMF code
# (OvmfPkg/Library/X86QemuLoadImageLib/X86QemuLoadImageLib.c: "CommandLine
# may be used uninitialized" - a false positive on this control flow).  OVMF
# builds with -Wall -Werror, so it becomes a build failure before any of our
# code is reached.  Suppress that one warning for the platform; it is a
# compiler-version accommodation, not a source change, and it is recorded
# here rather than in the pinned edk2 tree.
if ($dsc -notmatch '-Wno-maybe-uninitialized') {
    $anchor = "[BuildOptions]$nl"
    if ($dsc -notmatch [regex]::Escape($anchor)) {
        throw "OvmfPkgX64.dsc has no [BuildOptions] section"
    }
    $dsc = $dsc.Replace($anchor, "$anchor  GCC:*_*_*_CC_FLAGS = -Wno-maybe-uninitialized$nl")
}

[System.IO.File]::WriteAllText($dscPath, $dsc)
Write-Output "patched ${dscPath}: variant $Variant PCDs + DEBUG_INFO + serial base 0x2F8"
foreach ($probe in @(
    'PcdSse42HvForceX2ApicPlatform', 'PcdSse42HvLinuxDropIoApic', 'PcdSse42HvS3Enable',
    'PcdSse42HvS3TestArm', 'PcdSse42HvS3WakeChain', 'PcdSse42HvS3WakeChainPorts', 'PcdSse42HvVerbose',
    'PcdSse42HvS3ForceWakeChain', 'PcdPeiMemoryBinsEnable', 'PcdAcpiS3Enable')) {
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

if ($dsc -notmatch [regex]::Escape($LoaderInf)) {
    $dsc = ([regex]'(?m)^\[Components\]\r?\n').Replace(
        $dsc, "[Components]$nl  $LoaderInf$nl", 1)
    Write-Output "patched ${dscPath}: added the CI loader ($LoaderInf)"
}

[System.IO.File]::WriteAllText($dscPath, $dsc)

# ---------------------------------------------------------------------------
# 3) Patch the copied FDF: put the driver and the loader in [FV.DXEFV], the
#    uncompressed DXE FV that is wrapped into FVMAIN_COMPACT by the build.
#    Injecting after the build would mean editing a compressed FV, so it must
#    be here.
# ---------------------------------------------------------------------------
$fdfLines = [System.IO.File]::ReadAllLines($fdfPath)
$fdfText  = [System.IO.File]::ReadAllText($fdfPath)
$infLines = @(
    "INF  Sse42Hv/Sse42HvDxe/Sse42HvDxe.inf",
    "INF  $LoaderInf"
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
    $patched = @($before) + @("", "# CI rig: driver + loader embedded (docs/CI.md)") + $missingInf + @("") + @($after)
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
# 6) Build OVMF (DEBUG; driver prints on COM2, loader on COM1).
# ---------------------------------------------------------------------------
$buildScript = Join-Path $baseTools "Source/Python/build/build.py"
$buildArgs = @(
    "-u", $buildScript,
    "-p", $dscPath,
    "-a", "X64",
    "-t", $Toolchain,
    "-b", "DEBUG",
    "-D", ("DEBUG_ON_SERIAL_PORT=" + $(if ($DebugOnSerialPort) { "TRUE" } else { "FALSE" })),
    "-D", "NETWORK_TLS_ENABLE=FALSE",
    "-D", "SECURE_BOOT_ENABLE=FALSE",
    "-D", "TPM_ENABLE=FALSE",
    "-D", "SMM_REQUIRE=FALSE",
    "-n", "$Threads"
)

Write-Output "=== building rig OVMF variant=$Variant (DEBUG, $Toolchain, driver + $LoaderStage embedded) ==="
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

# ---------------------------------------------------------------------------
# 7) Verify the PCDs the variant asked for are the ones compiled into the
#    driver.  AutoGen.h is the authoritative compiled value; a stale cached
#    Build/ tree (or an insertion into a section EDK II ignores) fails here
#    instead of producing a firmware that silently boots the wrong profile.
# ---------------------------------------------------------------------------
$autogen = Get-ChildItem (Join-Path $buildDir "X64/Sse42Hv") -Recurse -Filter AutoGen.h -ErrorAction SilentlyContinue |
    Where-Object { (Get-Content $_.FullName -Raw) -match '_PCD_VALUE_PcdSse42HvForceX2ApicPlatform' } |
    Select-Object -First 1
if (-not $autogen) { throw "cannot find the driver AutoGen.h under $buildDir/X64/Sse42Hv" }
$autogenText = Get-Content $autogen.FullName -Raw

function Assert-AutogenPcd {
    param([string]$Text, [string]$Name, [int]$Expected, [string]$File)
    $m = [regex]::Match($Text, '_PCD_VALUE_' + [regex]::Escape($Name) + '\s+\(\(BOOLEAN\)\s*(\d)U\)')
    if (-not $m.Success) {
        throw ("AutoGen.h {0} does not define {1}; the DSC PCD did not reach the compiled module" -f $File, $Name)
    }
    $got = [int]$m.Groups[1].Value
    if ($got -ne $Expected) {
        throw ("PCD {0} compiled as {1}, expected {2} for variant {3}; the Build/ tree is stale" -f `
            $Name, $got, $Expected, $Variant)
    }
    Write-Output ("verified AutoGen PCD {0} = {1}" -f $Name, $got)
}

Assert-AutogenPcd $autogenText 'PcdSse42HvForceX2ApicPlatform' ([int]$ForceX2Apic) $autogen.FullName
Assert-AutogenPcd $autogenText 'PcdSse42HvLinuxDropIoApic' ([int]$LinuxDropIoApic) $autogen.FullName
Assert-AutogenPcd $autogenText 'PcdSse42HvExitDiag' ([int]$ExitDiag) $autogen.FullName
Assert-AutogenPcd $autogenText 'PcdSse42HvS3Enable' ([int]$S3Enable) $autogen.FullName
Assert-AutogenPcd $autogenText 'PcdSse42HvS3TestArm' ([int]$S3TestArm) $autogen.FullName
Assert-AutogenPcd $autogenText 'PcdSse42HvS3WakeChain' ([int]$S3WakeChain)
Assert-AutogenPcd $autogenText 'PcdSse42HvS3WakeChainPorts' ([int]$S3WakeChainPorts) $autogen.FullName
Assert-AutogenPcd $autogenText 'PcdSse42HvS3ForceWakeChain' ([int]$S3ForceWakeChain) $autogen.FullName
if ($null -ne $Verbose) {
    Assert-AutogenPcd $autogenText 'PcdSse42HvVerbose' ([int]$Verbose) $autogen.FullName
}

$destName = "OVMF-ci-$Variant.fd"
$dest = Join-Path $OutDir $destName
Copy-Item $fd $dest -Force
$hash = (Get-FileHash $dest -Algorithm SHA256).Hash
[System.IO.File]::WriteAllText((Join-Path $OutDir "OVMF-ci-$Variant.sha256"), "$hash  $destName`n")

Write-Output ("RIG FIRMWARE [{0}]: {1}  {2} B  sha256={3}" -f $Variant, $dest, (Get-Item $dest).Length, $hash)
exit 0
