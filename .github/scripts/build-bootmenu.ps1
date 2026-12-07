# CI helper: build the two UEFI applications of the USB boot image the same way
# the release workflow does.
#
#   * Sse42HvBootMenu.efi  - the boot manager, shipped as \EFI\BOOT\BOOTX64.EFI
#   * Sse42HvProbePayload.efi - test-only payload the release probe puts on a
#     throw-away copy of the image to exercise select -> LoadImage -> StartImage
#
# The applications are built from hw/release/bootmenu with a module-set DSC;
# they are NOT part of the driver's firmware volume and the driver's DSC is not
# touched.  Run build-profiles.ps1 first (or let this script stage the package
# DEC itself), then this script, then hw/release/mk_bootusb.py.
#
#   pwsh -File .github/scripts/build-bootmenu.ps1 `
#       -EdkRoot C:\edk2 -RepoRoot . -OutDir out/bootusb
#
# Fails the job on: build error, missing .efi, '- Failed -', or ANY compiler
# warning - the same rule build-profiles.ps1 applies to the driver.
#
# SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
# SPDX-License-Identifier: BSD-2-Clause-Patent

param(
    [Parameter(Mandatory = $true)][string]$EdkRoot,
    [Parameter(Mandatory = $true)][string]$RepoRoot,
    [string]$OutDir = "out/bootusb",
    [string]$Target = "RELEASE",
    [string]$Toolchain = "CLANGPDB",
    [string]$PackageName = "Sse42Hv",
    [string]$PythonCommand = "",
    [int]$Threads = 2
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

$baseTools = Join-Path $EdkRoot "BaseTools"
$log       = Join-Path $OutDir "build_bootmenu.log"

# ---------------------------------------------------------------------------
# 1) Stage the package pieces this build needs.
#    Sse42Hv/Sse42HvDxe/Sse42HvDxe.dec  - gSse42HvProtocolGuid (single source)
#    Sse42Hv/BootMenu/                  - the two applications + the DSC
#    The driver's own staging (build-profiles.ps1) is left untouched.
# ---------------------------------------------------------------------------
$pkg = Join-Path $EdkRoot $PackageName
New-Item -ItemType Directory -Force -Path (Join-Path $pkg "Sse42HvDxe") | Out-Null
Copy-Item (Join-Path $RepoRoot "Sse42HvDxe.dec") (Join-Path $pkg "Sse42HvDxe") -Force

$menuSrc = Join-Path (Join-Path (Join-Path $RepoRoot "hw") "release") "bootmenu"
$menuDst = Join-Path $pkg "BootMenu"
New-Item -ItemType Directory -Force -Path $menuDst | Out-Null
Get-ChildItem $menuSrc -File -Include *.c, *.h, *.inf, *.dsc -Recurse | ForEach-Object {
    Copy-Item $_.FullName $menuDst -Force
}
$staged = (Get-ChildItem $menuDst -File | Measure-Object).Count
Write-Output "staged $staged boot-menu source file(s) into $menuDst"

# ---------------------------------------------------------------------------
# 2) EDK II build environment (same shape as build-profiles.ps1 /
#    prepare-ovmf.ps1, so a Windows and a Linux runner both work).
# ---------------------------------------------------------------------------
$env:WORKSPACE       = $EdkRoot
$env:EDK_TOOLS_PATH  = $baseTools
$env:BASE_TOOLS_PATH = $baseTools
$env:CONF_PATH       = Join-Path $EdkRoot "Conf"
$env:PYTHON_COMMAND  = $PythonCommand
$env:PYTHONPATH      = Join-Path $baseTools "Source\Python"
$env:EDK_NO_MP       = "1"

foreach ($tool in @("make", "nasm")) {
    if (-not (Get-Command $tool -ErrorAction SilentlyContinue)) {
        throw "$tool is not on PATH; the workflow installs both (see docs/CI.md)"
    }
}

$env:PATH = if ($OnWindows) {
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

if (-not (Test-Path (Join-Path $env:CONF_PATH "tools_def.txt"))) {
    throw "Conf/tools_def.txt is missing; build EDK II BaseTools first (edksetup.bat Rebuild / make -C BaseTools)"
}

# ---------------------------------------------------------------------------
# 3) Build.
# ---------------------------------------------------------------------------
$buildScript = Join-Path $baseTools "Source/Python/build/build.py"
$buildArgs = @(
    "-u", $buildScript,
    "-p", "$PackageName/BootMenu/Sse42HvBootMenu.dsc",
    "-a", "X64",
    "-t", $Toolchain,
    "-b", $Target,
    "-n", "$Threads"
)

Write-Output "=== building the boot manager ($Target, $Toolchain) ==="
$sw = [Diagnostics.Stopwatch]::StartNew()
Push-Location $EdkRoot
# Windows PowerShell 5 turns redirected native stderr into a terminating error
# under "Stop"; build.py writes progress to stderr, so judge by the exit code.
$savedEap = $ErrorActionPreference
$ErrorActionPreference = "Continue"
$output = & $PythonCommand @buildArgs 2>&1
$rc = $LASTEXITCODE
$ErrorActionPreference = $savedEap
Pop-Location
$sw.Stop()
$output | Set-Content -Path $log -Encoding utf8
Write-Output ("boot menu build rc={0} wall={1:N1}s log={2}" -f $rc, $sw.Elapsed.TotalSeconds, $log)

$buildDir = Join-Path $EdkRoot "Build/Sse42HvBootUsb/${Target}_${Toolchain}/X64"
$artifacts = [ordered]@{
    Sse42HvBootMenu = Join-Path $buildDir "Sse42HvBootMenu.efi"
    Sse42HvProbePayload = Join-Path $buildDir "Sse42HvProbePayload.efi"
}

$warnings = @(Select-String -Path $log -Pattern 'warning:|warning C[0-9]+' -ErrorAction SilentlyContinue)
$errors = @(Select-String -Path $log -Pattern 'error [0-9A-Fa-f]{4}:|: error|error F002:|error 7000:|- Failed -' -ErrorAction SilentlyContinue)

if ($rc -ne 0 -or $warnings.Count -gt 0 -or $errors.Count -gt 0) {
    Write-Output ("BOOT MENU BUILD: FAILED (rc={0} warnings={1} errors={2})" -f $rc, $warnings.Count, $errors.Count)
    Get-Content $log -Tail 40 | ForEach-Object { Write-Output $_ }
    @($warnings + $errors) | Select-Object -First 20 | ForEach-Object { Write-Output $_.Line.Trim() }
    exit 1
}

$sums = @()
foreach ($name in $artifacts.Keys) {
    $path = $artifacts[$name]
    if (-not (Test-Path $path)) {
        Write-Output "BOOT MENU BUILD: FAILED - $name.efi was not produced"
        Get-Content $log -Tail 40 | ForEach-Object { Write-Output $_ }
        exit 1
    }

    $dest = Join-Path $OutDir ("{0}.efi" -f $name)
    Copy-Item $path $dest -Force
    $hash = (Get-FileHash $dest -Algorithm SHA256).Hash
    Write-Output ("{0}: {1} B sha256={2} warnings=0" -f $name, (Get-Item $dest).Length, $hash)
    $sums += ("{0}  {1}.efi" -f $hash, $name)
}

[System.IO.File]::WriteAllLines((Join-Path $OutDir "BOOTMENU.SHA256SUMS"), $sums)
Write-Output "BOOT MENU BUILD: OK"
exit 0
