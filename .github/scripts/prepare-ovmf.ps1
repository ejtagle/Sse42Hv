# CI helper: build a rig-only OVMF firmware with Sse42HvDxe and the CI
# launcher embedded in the DXE firmware volume.
#
# Why embed instead of booting a disk image: this Bochs build's OVMF has no
# working ATA BlockIo (hw/docs/project/BOCHS_TEST_RIG.md documents the
# blocker), so an ESP on ata0 never reaches BDS.  Embedding the driver and the
# launcher in the firmware volume removes the disk from the equation
# completely: no WinPE, no OS payload, no proprietary media.
#
#   powershell -File .github\scripts\prepare-ovmf.ps1 `
#       -EdkRoot C:\edk2 -RepoRoot . -OutDir out\ci-rig
#
# The edk2 tree must be checked out at the pinned commit (EDK2_SHA in
# .github/workflows/rig.yml) and its BaseTools already built.

param(
    [Parameter(Mandatory = $true)][string]$EdkRoot,
    [Parameter(Mandatory = $true)][string]$RepoRoot,
    [string]$OutDir = "out/ci-rig",
    [string]$PackageName = "Sse42Hv",
    [switch]$SkipSubmodules
)

$ErrorActionPreference = "Stop"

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
Get-ChildItem (Join-Path $RepoRoot "hw\ci\launcher") -File | ForEach-Object {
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
#    The debug PCDs are asserted, not rewritten: OVMF already builds with
#    INFO enabled and DEBUG_PRINT+CODE (no ASSERT halt), which is what the
#    driver's rig evidence was produced with.  If a future OVMF changes that,
#    this script fails instead of silently producing a quiet firmware.
# ---------------------------------------------------------------------------
$dscPath = Join-Path $EdkRoot "OvmfPkg\OvmfPkgX64.dsc"
$dsc = [System.IO.File]::ReadAllText($dscPath)

if ($dsc -notmatch 'PcdDebugPrintErrorLevel\|0x[0-9A-Fa-f]*40') {
    throw "OvmfPkgX64.dsc no longer enables DEBUG_INFO (PcdDebugPrintErrorLevel ...40); the KAT PASS lines would be suppressed"
}

$components = @(
    "  Sse42Hv/Sse42HvDxe/Sse42HvDxe.inf",
    "  Sse42Hv/CiLauncher/CiLauncher.inf"
)
$missing = @($components | Where-Object { $dsc -notmatch [regex]::Escape($_.Trim()) })
if ($missing.Count -gt 0) {
    if ($dsc -notmatch '(?m)^\[Components\]') {
        throw "OvmfPkgX64.dsc has no [Components] section"
    }
    # Insert only what is missing: re-running against a cached tree that
    # already has one of the two modules must not add a duplicate component.
    $insert = "[Components]`r`n" + ($missing -join "`r`n") + "`r`n"
    $dsc = ([regex]'(?m)^\[Components\]\r?\n').Replace($dsc, $insert, 1)
    [System.IO.File]::WriteAllText($dscPath, $dsc)
    Write-Output "patched $dscPath with $($missing.Count) missing component(s)"
} else {
    Write-Output "$dscPath already has the CI components"
}

if ($dsc -notmatch 'PcdSerialRegisterBase\|0x2F8') {
    if ($dsc -match 'PcdSerialRegisterBase\|') {
        $dsc = [regex]::Replace($dsc, '(PcdSerialRegisterBase\|)0x[0-9A-Fa-f]+', '${1}0x2F8')
    } else {
        # Append to the first [PcdsFixedAtBuild] section (before the next
        # section header).  The PCD is FixedAtBuild in MdeModulePkg.dec.
        $anchor = '(?m)^\[PcdsFixedAtBuild\]\r?\n'
        if ($dsc -notmatch $anchor) {
            throw "OvmfPkgX64.dsc has no [PcdsFixedAtBuild] section for PcdSerialRegisterBase"
        }
        $dsc = ([regex]$anchor).Replace(
            $dsc,
            "[PcdsFixedAtBuild]`r`n  # CI rig: driver log on COM2, launcher on COM1`r`n  gEfiMdeModulePkgTokenSpaceGuid.PcdSerialRegisterBase|0x2F8`r`n",
            1)
    }
    [System.IO.File]::WriteAllText($dscPath, $dsc)
    Write-Output "patched ${dscPath}: PcdSerialRegisterBase=0x2F8"
} else {
    Write-Output "$dscPath already has PcdSerialRegisterBase=0x2F8"
}

# ---------------------------------------------------------------------------
# 3) Patch OvmfPkgX64.fdf: put both modules in [FV.DXEFV], the uncompressed
#    DXE FV that is wrapped into FVMAIN_COMPACT by the build.  Injecting after
#    the build would mean editing a compressed FV, so it must be here.
# ---------------------------------------------------------------------------
$fdfPath = Join-Path $EdkRoot "OvmfPkg\OvmfPkgX64.fdf"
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
    [System.IO.File]::WriteAllLines($fdfPath, $patched)
    Write-Output "patched ${fdfPath}: added $($infLines.Count) INF lines to [FV.DXEFV]"
} else {
    Write-Output "$fdfPath already has the CI INF lines"
}

# ---------------------------------------------------------------------------
# 4) OVMF needs the OpenSSL submodule when CryptoPkg is built.  The workflow
#    restores it from cache; initialise it here if the cache was cold.
# ---------------------------------------------------------------------------
$openssl = Join-Path $EdkRoot "CryptoPkg\Library\OpensslLib\openssl\crypto"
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
# 5) Build OVMF (DEBUG, serial debug on COM1; the driver prints on COM2).
# ---------------------------------------------------------------------------
$env:WORKSPACE       = $EdkRoot
$env:EDK_TOOLS_PATH  = Join-Path $EdkRoot "BaseTools"
$env:BASE_TOOLS_PATH = $env:EDK_TOOLS_PATH
$env:CONF_PATH       = Join-Path $EdkRoot "Conf"
$env:PYTHON_COMMAND  = "python"
$env:PYTHONPATH      = Join-Path $EdkRoot "BaseTools\Source\Python"
$env:EDK_NO_MP       = "1"
$llvm = if ($env:LLVM_ROOT) { $env:LLVM_ROOT } else { "C:\Program Files\LLVM\bin" }
$env:PATH = (@(
    (Join-Path $EdkRoot "BaseTools\Bin\Win32"),
    (Join-Path $EdkRoot "BaseTools\BinWrappers\WindowsLike"),
    $llvm,
    $env:PATH
) -join ";")

$build = "python -u BaseTools\Source\Python\build\build.py " +
         "-p OvmfPkg\OvmfPkgX64.dsc -a X64 -t CLANGPDB -b DEBUG " +
         "-D DEBUG_ON_SERIAL_PORT=FALSE -D NETWORK_TLS_ENABLE=FALSE " +
         "-D SECURE_BOOT_ENABLE=FALSE -D TPM_ENABLE=FALSE -D SMM_REQUIRE=FALSE " +
         "-n 4 > `"$log`" 2>&1"

Write-Output "=== building rig OVMF (DEBUG, driver + CI launcher embedded) ==="
$sw = [Diagnostics.Stopwatch]::StartNew()
Push-Location $EdkRoot
cmd /c $build
$rc = $LASTEXITCODE
Pop-Location
$sw.Stop()
Write-Output ("OVMF build rc={0} wall={1:N1}s log={2}" -f $rc, $sw.Elapsed.TotalSeconds, $log)

if ($rc -ne 0) {
    Write-Output "--- last 60 OVMF log lines ---"
    Get-Content $log -Tail 60
    exit 1
}

$warnings = @()
if (Test-Path $log) {
    $warnings = @(Select-String -Path $log -Pattern 'warning:' |
        Where-Object { $_.Line -match 'Sse42Hv|CiLauncher' })
}
if ($warnings.Count -gt 0) {
    Write-Output "OVMF build produced $($warnings.Count) warning(s) in the CI modules:"
    $warnings | Select-Object -First 20 | ForEach-Object { "  " + $_.Line.Trim() }
    exit 1
}

$fd = Join-Path $EdkRoot "Build\OvmfX64\DEBUG_CLANGPDB\FV\OVMF.fd"
if (-not (Test-Path $fd)) { throw "OVMF build succeeded but $fd is missing" }

$dest = Join-Path $OutDir "OVMF-ci.fd"
Copy-Item $fd $dest -Force
$hash = (Get-FileHash $dest -Algorithm SHA256).Hash
[System.IO.File]::WriteAllText((Join-Path $OutDir "OVMF-ci.sha256"), "$hash  OVMF-ci.fd`n")

Write-Output ("RIG FIRMWARE: {0}  {1} B  sha256={2}" -f $dest, (Get-Item $dest).Length, $hash)
exit 0
