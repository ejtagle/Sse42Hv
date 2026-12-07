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
    [string[]]$Profiles = @("prod", "lin", "diag", "x2", "s3test")
)

$ErrorActionPreference = "Stop"

$EdkRoot  = (Resolve-Path $EdkRoot).Path
$RepoRoot = (Resolve-Path $RepoRoot).Path
$OutDir   = Join-Path $RepoRoot $OutDir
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

$dscPath = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
$dscPristine = [System.IO.File]::ReadAllText($dscPath)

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
#      prod   shipping PCDs, ERROR only, no stats/trace
#      lin    prod + LinuxDropIoApic
#      diag   prod + DEBUG INFO + ExitStats + HotPathTrace + ExitDiag,
#             ASSERT ON, SSE42HV_DEBUG_CHECKS=1
#      x2     prod + ForceX2ApicPlatform + LinuxDropIoApic
#      s3test diag + S3Enable + S3TestArm + S3WakeChainPorts
# ---------------------------------------------------------------------------
function Get-ProfileDsc {
    param([string]$Profile)

    $diagLike = $Profile -in @("diag", "s3test")
    $linux    = $Profile -in @("lin", "x2", "s3test")
    $x2       = ($Profile -eq "x2")
    $s3       = ($Profile -eq "s3test")
    $stats    = $diagLike
    $checks   = if ($diagLike) { 1 } else { 0 }
    $dbg      = if ($diagLike) { "0x80000040" } else { "0x80000000" }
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
    $txt = [regex]::Replace($txt, "(PcdSse42HvVm86GpHalt\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvHideSse41\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvTestTriggerS3\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvKvmCompat\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvCpuGateFault\|)(0|1)", '${1}0')
    $txt = [regex]::Replace($txt, "(PcdSse42HvForceX2ApicPlatform\|)(TRUE|FALSE)", ('${1}' + (& $bool $x2)))
    $txt = [regex]::Replace($txt, "(PcdSse42HvS3TestArm\|)(TRUE|FALSE)", ('${1}' + (& $bool $s3)))
    $txt = [regex]::Replace($txt, "(PcdSse42HvS3Enable\|)(TRUE|FALSE)", ('${1}' + (& $bool $s3)))
    $txt = [regex]::Replace($txt, "(PcdSse42HvS3WakeChainPorts\|)(TRUE|FALSE)", ('${1}' + (& $bool $s3)))
    $txt = [regex]::Replace($txt, "(PcdSse42HvSerialLog\|)(TRUE|FALSE)", '${1}TRUE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvHwConsole\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvHwConsoleHoldMs\|)[0-9]+", '${1}0')
    $txt = [regex]::Replace($txt, "(PcdSse42HvPanicTest\|)[0-9]+", '${1}0')
    $txt = [regex]::Replace($txt, "(PcdSse42HvDebugTransport\|)[0-9]+", '${1}0')
    # Deferred launch is the shipped path; entry launch is experimental.
    $txt = [regex]::Replace($txt, "(PcdSse42HvLaunchAtEntry\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvThunkNestedPm\|)(TRUE|FALSE)", '${1}FALSE')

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
