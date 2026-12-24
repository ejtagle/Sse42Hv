# CI helper: build the five driver profiles exactly the way
# tools\build_hw.ps1 / tools\build_v*.ps1 do it.
#
# Why a separate script: the committed build helpers are evidence artefacts.
# They hard-code the private workspace root, the private package directory
# (Sse42HvHW / Sse42HvV56) and the local edk2 tree.  CI has a clean checkout,
# a pinned edk2 tree and must not write into the evidence scripts.  The PCD
# table below is a deliberate copy of tools\build_hw.ps1 lines 97-157; if that
# table changes, change this one in the same commit and say so in docs/CI.md.
#
#   powershell -File .github\scripts\build-profiles.ps1 `
#       -EdkRoot C:\edk2 -RepoRoot . -OutDir out\ci-efi
#
# Fails the job on: build error, missing .efi, '- Failed -', or ANY compiler
# warning.  A warning in a shipped-profile build is treated as a defect, not
# as noise (the project's rule is that an unverified/ugly build is not green).

param(
    [Parameter(Mandatory = $true)][string]$EdkRoot,
    [Parameter(Mandatory = $true)][string]$RepoRoot,
    [string]$OutDir = "out/ci-efi",
    [string]$Target = "RELEASE",
    [string]$PackageName = "Sse42Hv",
    [string]$OutputDirName = "Sse42HvCI",
    #
    # The build gate builds all five profiles.  The release workflow only needs
    # the shipping one, and passes "-Profiles prod" so it does not spend the
    # gate's time again; the default keeps build.yml's behaviour unchanged.
    #
    [string[]]$Profiles = @("prod", "lin", "diag", "x2", "s3test"),
    #
    # TEST ONLY (the inactive-hypervisor arm): force a CPU-gate refusal
    # (PcdSse42HvCpuGateFault = 1..4) so the boot manager meets a driver whose
    # entry point returns EFI_UNSUPPORTED and publishes a refusal record.  The
    # five shipped profiles, and the release build, always pass the default 0.
    #
    [ValidateRange(0, 4)][int]$CpuGateFault = 0,
    #
    # AMD-V evidence build: run the M1/M2/M3a/M3b/M3c/EVENTINJ/decode self-test
    # cascade from the AMD gate before installing the backend.  Off by default:
    # the shipped image carries both back-ends (it always does now) but does not
    # spend boot time re-proving the emulator on every AMD machine.  The
    # -SvmLaunch spelling is kept as an alias for the old bring-up switch.
    #
    [switch]$SvmSelftest,
    [switch]$SvmLaunch,
    #
    # TEST/RIG ONLY (the Bochs OHCI-USB arms): force the ExitBootServices
    # launch (PcdSse42HvLaunchAtEntry=FALSE) for a prod build.  Bochs's RSM
    # cannot restore an SMM entered from VMX guest mode (it restores "VMX host
    # mode" and then panics with "attempt to clear CR0.NE in vmx mode"), and
    # SeaBIOS's USB-legacy INT 13h path takes SMIs, so the USB-boot arms run
    # this build.  Every shipped image, and every ATA/OVMF arm, keeps the
    # shipped entry-time default.  Never used for a release.
    #
    [switch]$DeferredLaunch
)

$ErrorActionPreference = "Stop"

$EdkRoot  = (Resolve-Path $EdkRoot).Path
$RepoRoot = (Resolve-Path $RepoRoot).Path
#
# -OutDir may be absolute (tools/capture_screens.py and the operator rig pass an
# absolute path) or relative to the repo root (the workflow's default).  Join-Path
# does not handle an absolute child: it concatenates into "C:\repo\C:\repo\out"
# and New-Item then fails with "the provided path format is not supported".
#
if ($OutDir -notmatch '^[A-Za-z]:[\\/]|^\\\\|^/') {
    $OutDir = Join-Path $RepoRoot $OutDir
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$profiles = @($Profiles | Where-Object { $_ })

# ---------------------------------------------------------------------------
# 1) Stage the repository as an EDK II package: <EdkRoot>\Sse42Hv\
#    Sse42HvDxe\  <- the root driver sources
#    Sse42HvSerialLib\ <- the serial library
#    The DSC/INF already say "Sse42Hv/...", so no path rewriting is needed.
# ---------------------------------------------------------------------------
$pkg = Join-Path $EdkRoot $PackageName
if (Test-Path $pkg) { Remove-Item -Recurse -Force $pkg }
New-Item -ItemType Directory -Force -Path (Join-Path $pkg "Sse42HvDxe") | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $pkg "Sse42HvSerialLib") | Out-Null

$exts = @("*.c", "*.h", "*.S", "*.asm", "*.inf", "*.dsc", "*.dec")
$synced = 0
foreach ($ext in $exts) {
    Get-ChildItem (Join-Path $RepoRoot $ext) -File | ForEach-Object {
        Copy-Item $_.FullName (Join-Path $pkg "Sse42HvDxe") -Force
        $synced++
    }
}
Get-ChildItem (Join-Path $RepoRoot "Sse42HvSerialLib") -File | ForEach-Object {
    Copy-Item $_.FullName (Join-Path $pkg "Sse42HvSerialLib") -Force
    $synced++
}
#
# The source tree is modular: the VT-x backend lives in hw/vmx/ and the AMD-V
# backend in hw/svm/.  EDK II modules are flat, so stage every module tree next
# to the root sources; the INF lists them by bare name and fails loudly if this
# copy is missing.
#
$moduleDirs = @("vmx", "emu", "cpuid", "s3", "guest", "platform", "gfx", "svm")
foreach ($moduleDir in $moduleDirs) {
    $moduleSrc = Join-Path (Join-Path $RepoRoot "hw") $moduleDir
    if (-not (Test-Path $moduleSrc)) { throw "missing module source tree: $moduleSrc" }
    Get-ChildItem $moduleSrc -File | ForEach-Object {
        Copy-Item $_.FullName (Join-Path $pkg "Sse42HvDxe") -Force
        $synced++
    }
}
# CI stages the package as "Sse42Hv", which is what the committed INF/DSC
# already say.  The rewrite exists so the same script can build a private
# package name (like tools\build_hw.ps1 does) without touching the shared one.
if ($PackageName -ne "Sse42Hv") {
    foreach ($f in @(Get-ChildItem $pkg -Recurse -File -Include *.inf, *.dsc)) {
        $t = [System.IO.File]::ReadAllText($f.FullName)
        if ($t.Contains("Sse42Hv/")) {
            [System.IO.File]::WriteAllText($f.FullName, $t.Replace("Sse42Hv/", "$PackageName/"))
        }
    }
}
Write-Output "staged $synced source files into $pkg"

# ---------------------------------------------------------------------------
# 1b) Build identity.  The banner's version string is
#     SSE42HV_VERSION_BASE " build " SSE42HV_BUILD_COMMIT, and the commit is
#     the one thing that can be checked against the repository.  Generate it
#     into the staged package (hw/platform/Sse42HvVersion.h includes it when present);
#     a checkout without .git falls back to "unversioned" instead of inventing
#     a version.
# ---------------------------------------------------------------------------
$commit = "unversioned"
try {
    $rev = (& git -C $RepoRoot rev-parse --short HEAD 2>$null)
    if ($LASTEXITCODE -eq 0 -and $rev) { $commit = ($rev | Select-Object -First 1).Trim() }
} catch {
    $commit = "unversioned"
}
@(
    "/** @file",
    "  GENERATED by .github/scripts/build-profiles.ps1 - do not edit.",
    "  The build identity of this .efi: the commit it was built from.",
    "**/",
    "#ifndef SSE42HV_BUILD_ID_H_",
    "#define SSE42HV_BUILD_ID_H_",
    "#define SSE42HV_BUILD_COMMIT ""$commit""",
    "#endif"
) | Set-Content -Path (Join-Path $pkg "Sse42HvDxe\Sse42HvBuildId.h") -Encoding ascii
Write-Output "build identity: commit=$commit"

$dscPath = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
$dscPristine = [System.IO.File]::ReadAllText($dscPath)

#
# ONE IMAGE, BOTH BACK-ENDS.  The AMD-V backend is compiled in unconditionally
# (no build switch exists), so every profile - including the five shipped ones
# - contains the VT-x path and the AMD-V/SVM path, and the CPU gate picks one
# at runtime from the CPUID vendor string (hw/platform/Sse42HvBackend.h).
# There is nothing to rewrite for a normal build.  SvmBuildFlags.h holds only
# the diagnostic switches: the evidence build turns on the M1..M3c cascade that
# proves the backend on a Bochs K8 before it installs; that is a diagnostic,
# not a profile.
#
$svmFlags = Join-Path $pkg "Sse42HvDxe\SvmBuildFlags.h"
$svmSelftest = ($SvmSelftest -or $SvmLaunch)
if ($svmSelftest) {
    $flags = [System.IO.File]::ReadAllText($svmFlags)
    $flags = $flags.Replace("#define SSE42HV_SVM_SELFTEST 0", "#define SSE42HV_SVM_SELFTEST 1")
    [System.IO.File]::WriteAllText($svmFlags, $flags)
    Write-Output "AMD-V evidence build: SSE42HV_SVM_SELFTEST=1 (M1..M3c run before install)"
}
if ($svmSelftest -and $SvmLaunch -and -not $SvmSelftest) {
    Write-Output "note: -SvmLaunch is the old name of -SvmSelftest; using the evidence build"
}

# ---------------------------------------------------------------------------
# 2) EDK II build environment.
# ---------------------------------------------------------------------------
$env:WORKSPACE       = $EdkRoot
$env:EDK_TOOLS_PATH  = Join-Path $EdkRoot "BaseTools"
$env:BASE_TOOLS_PATH = $env:EDK_TOOLS_PATH
$env:CONF_PATH       = Join-Path $EdkRoot "Conf"
$env:PYTHON_COMMAND  = "python"
$env:PYTHONPATH      = Join-Path $EdkRoot "BaseTools\Source\Python"
$env:EDK_NO_MP       = "1"
# The CI image installs GNU make and NASM; fail with a readable message here
# rather than with EDK II's "Failed to execute command" 20 lines down.
foreach ($tool in @("make", "nasm")) {
    if (-not (Get-Command $tool -ErrorAction SilentlyContinue)) {
        throw "$tool is not on PATH; the workflow installs both (see docs/CI.md)"
    }
}

# LLVM (clang/lld-link/llvm-lib) is installed on the runner image; allow a
# caller to point at another root through LLVM_ROOT.
$llvm = if ($env:LLVM_ROOT) { $env:LLVM_ROOT } else { "C:\Program Files\LLVM\bin" }
$env:PATH = (@(
    (Join-Path $EdkRoot "BaseTools\Bin\Win32"),
    (Join-Path $EdkRoot "BaseTools\BinWrappers\WindowsLike"),
    $llvm,
    $env:PATH
) -join ";")

# ---------------------------------------------------------------------------
# 3) Per-profile PCD rewriting.  Mirrors tools\build_hw.ps1:
#      prod   shipping PCDs, ERROR + the one-shot MILESTONE level
#             (DEBUG_EVENT; hw/platform/Internal.h), no generic INFO, no
#             stats/trace
#      lin    prod + LinuxDropIoApic
#      diag   prod + DEBUG INFO + ExitStats + HotPathTrace + ExitDiag,
#             ASSERT ON, SSE42HV_DEBUG_CHECKS=1
#      x2     prod + ForceX2ApicPlatform + LinuxDropIoApic
#      s3test diag + S3WakeChainPorts (S3 itself has no PCD - it is
#             unconditional, so the profile only adds the rig port channel)
# ---------------------------------------------------------------------------
function Get-ProfileDsc {
    param([string]$Profile)

    $diagLike = $Profile -in @("diag", "s3test")
    $linux    = $Profile -in @("lin", "x2", "s3test")
    $x2       = ($Profile -eq "x2")
    $s3       = ($Profile -eq "s3test")
    $stats    = $diagLike
    $checks   = if ($diagLike) { 1 } else { 0 }
    # ERROR | DEBUG_EVENT (the milestone level, 0x00080000).  NOT ERROR|INFO:
    # DEBUG_INFO is used throughout the VM-exit path (see Sse42HvDxe.dsc).
    $dbg      = if ($diagLike) { "0x80080040" } else { "0x80080000" }
    $prop     = if ($diagLike) { "0x7" } else { "0x6" }

    $txt = $dscPristine
    $txt = $txt.Replace("OUTPUT_DIRECTORY               = Build/Sse42Hv",
                        "OUTPUT_DIRECTORY               = Build/$OutputDirName")
    $txt = $txt.Replace("-DSSE42HV_EXIT_BENCH=0",
                        "-DSSE42HV_EXIT_BENCH=0 -DSSE42HV_DEBUG_CHECKS=$checks")

    $bool = { param($v) if ($v) { "TRUE" } else { "FALSE" } }
    $txt = [regex]::Replace($txt, "(PcdSse42HvLinuxDropIoApic\|)(TRUE|FALSE)", ('${1}' + (& $bool $linux)))
    $txt = [regex]::Replace($txt, "(PcdSse42HvExitStats\|)(TRUE|FALSE)", ('${1}' + (& $bool $stats)))
    $txt = [regex]::Replace($txt, "(PcdSse42HvHotPathTrace\|)(TRUE|FALSE)", ('${1}' + (& $bool $stats)))
    $txt = [regex]::Replace($txt, "(PcdSse42HvExitDiag\|)(TRUE|FALSE)", ('${1}' + (& $bool $stats)))
    $txt = [regex]::Replace($txt, "(PcdDebugPrintErrorLevel\|)0x[0-9A-Fa-f]+", ('${1}' + $dbg))
    $txt = [regex]::Replace($txt, "(PcdFixedDebugPrintErrorLevel\|)0x[0-9A-Fa-f]+", ('${1}' + $dbg))
    $txt = [regex]::Replace($txt, "(PcdDebugPropertyMask\|)0x[0-9A-Fa-f]+", ('${1}' + $prop))
    # The rig profiles keep the shipped values for everything that is not the
    # subject of the profile.  Explicit rewrites make the image independent of
    # any stale value left in a working copy.
    #
    # -DeferredLaunch is the TEST-ONLY Bochs OHCI-USB workaround (see the
    # parameter comment): it forces the EBS launch for that one rig build.
    # Without it the DSC's shipped default (entry-time launch, TRUE) is kept.
    #
    if ($DeferredLaunch) {
        $txt = [regex]::Replace($txt, "(PcdSse42HvLaunchAtEntry\|)(TRUE|FALSE)", '${1}FALSE')
    }
    $txt = [regex]::Replace($txt, "(PcdSse42HvVm86GpHalt\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvHideSse41\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvTestTriggerS3\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvKvmCompat\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvCpuGateFault\|)\d+", ('${1}' + $CpuGateFault))
    $txt = [regex]::Replace($txt, "(PcdSse42HvForceX2ApicPlatform\|)(TRUE|FALSE)", ('${1}' + (& $bool $x2)))
    # S3 itself has no build switch (the two legacy PCDs were deleted
    # 2026-12-12); only the rig-only wake-vector announce ports are flipped.
    $txt = [regex]::Replace($txt, "(PcdSse42HvS3WakeChainPorts\|)(TRUE|FALSE)", ('${1}' + (& $bool $s3)))
    $txt = [regex]::Replace($txt, "(PcdSse42HvSerialLog\|)(TRUE|FALSE)", '${1}TRUE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvHwConsole\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvHwConsoleHoldMs\|)[0-9]+", '${1}0')
    $txt = [regex]::Replace($txt, "(PcdSse42HvPanicTest\|)[0-9]+", '${1}0')
    $txt = [regex]::Replace($txt, "(PcdSse42HvDebugTransport\|)[0-9]+", '${1}0')
    # Entry-time launch and nested PM inside the thunk are the shipped
    # defaults (the DSC says TRUE) - no override here.

    return $txt
}

# ---------------------------------------------------------------------------
# 4) Build each profile, fail on warnings, collect the .efi + sha256.
# ---------------------------------------------------------------------------
$builds = @()
$failed = $false
$sumPath = Join-Path $OutDir "SHA256SUMS"

Push-Location $EdkRoot
try {
    foreach ($profile in $profiles) {
        $dsc = Get-ProfileDsc -Profile $profile
        [System.IO.File]::WriteAllText($dscPath, $dsc)

        $log = Join-Path $OutDir "build_$profile.log"
        $cmd = "python -u BaseTools\Source\Python\build\build.py " +
               "-p $PackageName\Sse42HvDxe\Sse42HvDxe.dsc -a X64 -t CLANGPDB " +
               "-b $Target -n 4 > `"$log`" 2>&1"
        Write-Output "=== build profile=$profile target=$Target ==="
        $sw = [Diagnostics.Stopwatch]::StartNew()
        cmd /c $cmd
        $rc = $LASTEXITCODE
        $sw.Stop()

        $efi = Join-Path $EdkRoot "Build\$OutputDirName\${Target}_CLANGPDB\X64\Sse42HvDxe.efi"
        $warnings = @()
        $errors = @()
        if (Test-Path $log) {
            $warnings = @(Select-String -Path $log -Pattern 'warning:|warning C[0-9]+' -ErrorAction SilentlyContinue)
            $errors = @(Select-String -Path $log -Pattern 'error [0-9A-Fa-f]{4}:|: error|error F002:|error 7000:|- Failed -' -ErrorAction SilentlyContinue)
        }

        $ok = ($rc -eq 0) -and (Test-Path $efi) -and ($warnings.Count -eq 0) -and ($errors.Count -eq 0)
        if (-not $ok) {
            $failed = $true
            Write-Output ("PROFILE {0}: FAIL rc={1} efi={2} warnings={3} errors={4} wall={5:N1}s" -f `
                $profile, $rc, (Test-Path $efi), $warnings.Count, $errors.Count, $sw.Elapsed.TotalSeconds)
            if (Test-Path $log) {
                Write-Output "--- last 40 log lines ---"
                Get-Content $log -Tail 40
                Write-Output "--- warnings / errors ---"
                @($warnings + $errors) | Select-Object -First 20 | ForEach-Object { $_.Line.Trim() }
            }
            continue
        }

        $dest = Join-Path $OutDir ("Sse42HvDxe_{0}.efi" -f $profile)
        Copy-Item $efi $dest -Force
        # Keep the linker map next to the image: tools/isa_guard.py needs it to
        # name the enclosing function of a disallowed instruction, and the next
        # profile's build overwrites the one under Build/.
        $map = Get-ChildItem (Join-Path $EdkRoot "Build\$OutputDirName") -Recurse -File `
            -Filter "Sse42HvDxe.map" -ErrorAction SilentlyContinue |
            Sort-Object LastWriteTime -Descending | Select-Object -First 1
        if ($map) {
            Copy-Item $map.FullName (Join-Path $OutDir ("Sse42HvDxe_{0}.map" -f $profile)) -Force
        } else {
            Write-Output "WARNING: ${profile}: Sse42HvDxe.map not found; ISA guard will not name functions"
        }
        $hash = (Get-FileHash $dest -Algorithm SHA256).Hash
        $size = (Get-Item $dest).Length
        $builds += [pscustomobject]@{ Profile = $profile; Path = $dest; Sha256 = $hash; Bytes = $size }
        Write-Output ("PROFILE {0}: OK {1} B sha256={2} warnings=0 wall={3:N1}s" -f `
            $profile, $size, $hash, $sw.Elapsed.TotalSeconds)
    }
} finally {
    Pop-Location
}

if ($builds.Count -gt 0) {
    $lines = $builds | Sort-Object Profile | ForEach-Object { "{0}  {1}" -f $_.Sha256, (Split-Path $_.Path -Leaf) }
    [System.IO.File]::WriteAllLines($sumPath, $lines)
    Write-Output "wrote $sumPath"
}

if ($failed -or $builds.Count -ne $profiles.Count) {
    Write-Output ("BUILD PROFILES: FAILED ({0}/{1} built)" -f $builds.Count, $profiles.Count)
    exit 1
}

Write-Output ("BUILD PROFILES: OK ({0}/{1})" -f $builds.Count, $profiles.Count)
exit 0
