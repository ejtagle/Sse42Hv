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
    [int]$Threads = 2,
    #
    # Extra preprocessor defines for THIS build, space-separated, e.g.
    #   -Defines "SSE42HV_BOOTMENU_INSTALL_AUTOTEST=1"
    # The GPT/ESP probe builds a no-keyboard installer this way; the shipped
    # image never sets a define and therefore never contains the autotest.
    #
    [string]$Defines = ""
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
#
# The installer (scan / install / verify / repair) lives in hw/install: the C
# sources are compiled into this application, and the two generated headers are
# the exact stage-1 and ESP boot-sector bytes it writes.  One copy in git.
#
#
# The VT-x/AMD-V auto-enable reader and analyser live in hw/bios and are
# compiled into the menu: the [V] flow reads the flash through VtxReadRom() and
# derives the NVRAM bit with VtxRomAnalyse().  One copy in git, staged flat.
#
$biosSrc = Join-Path (Join-Path $RepoRoot "hw") "bios"
foreach ($name in @("vtx_types.h", "vtx_rom_read.c", "vtx_rom_read.h",
                    "vtx_rom_analyse.c", "vtx_rom_analyse.h")) {
    $src = Join-Path $biosSrc $name
    if (-not (Test-Path $src)) { throw "missing ROM reader/analyser source: $src" }
    Copy-Item $src $menuDst -Force
}

$installSrc = Join-Path (Join-Path $RepoRoot "hw") "install"
if (-not (Test-Path $installSrc)) { throw "missing installer source tree: $installSrc" }
Get-ChildItem $installSrc -File -Recurse -Include *.c, *.h | ForEach-Object {
    Copy-Item $_.FullName $menuDst -Force
}
#
# A build with extra defines is a TEST build (the GPT/ESP probe's no-keyboard
# installer).  -Defines appends to the staged DSC's [BuildOptions], which is the
# last section of that file; EDK II concatenates matching BuildOptions lines.
#
if ($Defines -ne "") {
    $extra = ($Defines -split '\s+' | Where-Object { $_ -ne "" } | ForEach-Object { "-D$_" }) -join " "
    Add-Content -Path (Join-Path $menuDst "Sse42HvBootMenu.dsc") -Encoding ascii -Value @(
        "",
        "#",
        "# TEST BUILD (-Defines): not a shipped image.",
        "#",
        "  CLANGPDB:*_*_X64_CC_FLAGS = $extra"
    )
    Write-Output "test build defines: $extra"
}
#
# The graphics primitives/font and the GOP+VBE discovery are shared with the
# DXE driver's panic screen.  They live at the repository root (the driver is
# their primary module) and are staged into this module's directory; there is
# one copy in git, and the boot-menu INF lists the staged files.
#
foreach ($shared in @("hw/gfx/Sse42HvGfxProtocol.h", "hw/gfx/Sse42HvGfxDraw.c", "hw/gfx/Sse42HvGfxDraw.h",
                      "hw/gfx/Sse42HvGfxVideo.c", "hw/gfx/Sse42HvGfxVideo.h",
                      "hw/gfx/Sse42HvGfxFont.h", "hw/platform/Sse42HvVersion.h",
                      "hw/cpuid/Sse42HvCpuidEvidence.h",
                      "hw/platform/Sse42HvRefusal.h")) {
    $src = Join-Path $RepoRoot $shared
    if (-not (Test-Path $src)) { throw "missing shared source: $src" }
    Copy-Item $src $menuDst -Force
}

#
# The GfxPack decoder (hw/fonts/gfxdecode), the committed faces
# (hw/fonts/data) and picojpeg (hw/fonts/picojpeg) are staged flat, so the
# module builds from one directory while git keeps one copy of each.  The
# decoder is the same source hw/fonts/gfxunpack-demo links on the host.
#
$gfxTrees = @(
    @{ Dir = "hw/fonts/gfxdecode"; Filter = @("*.c", "*.h") },
    @{ Dir = "hw/fonts/data";      Filter = @("*.c", "*.h") },
    @{ Dir = "hw/fonts/picojpeg";  Filter = @("*.c", "*.h") }
)
foreach ($tree in $gfxTrees) {
    $dir = Join-Path $RepoRoot $tree.Dir
    if (-not (Test-Path $dir)) { throw "missing graphics source tree: $dir" }
    foreach ($pattern in $tree.Filter) {
        Get-ChildItem (Join-Path $dir $pattern) -File | ForEach-Object {
            Copy-Item $_.FullName $menuDst -Force
        }
    }
}

#
# Build identity: the commit this .efi was produced from.  A checkout without
# .git (a source tarball) falls back to "unversioned" rather than inventing a
# version; the banner then says so.
#
$commit = "unversioned"
try {
    $rev = (& git -C $RepoRoot rev-parse --short HEAD 2>$null)
    if ($LASTEXITCODE -eq 0 -and $rev) { $commit = ($rev | Select-Object -First 1).Trim() }
} catch {
    $commit = "unversioned"
}
@(
    "/** @file",
    "  GENERATED by .github/scripts/build-bootmenu.ps1 - do not edit.",
    "  The build identity of this .efi: the commit it was built from.",
    "**/",
    "#ifndef SSE42HV_BUILD_ID_H_",
    "#define SSE42HV_BUILD_ID_H_",
    "#define SSE42HV_BUILD_COMMIT ""$commit""",
    "#endif"
) | Set-Content -Path (Join-Path $menuDst "Sse42HvBuildId.h") -Encoding ascii
Write-Output "boot-menu build identity: commit=$commit"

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
    # Keep the linker map beside the image for tools/isa_guard.py function
    # attribution (see docs/ISA_BASELINE.md).
    $map = Get-ChildItem (Join-Path $EdkRoot "Build/Sse42HvBootUsb") -Recurse -File `
        -Filter "$name.map" -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if ($map) {
        Copy-Item $map.FullName (Join-Path $OutDir ("{0}.map" -f $name)) -Force
    }
    $hash = (Get-FileHash $dest -Algorithm SHA256).Hash
    Write-Output ("{0}: {1} B sha256={2} warnings=0" -f $name, (Get-Item $dest).Length, $hash)
    $sums += ("{0}  {1}.efi" -f $hash, $name)
}

[System.IO.File]::WriteAllLines((Join-Path $OutDir "BOOTMENU.SHA256SUMS"), $sums)
Write-Output "BOOT MENU BUILD: OK"
exit 0
