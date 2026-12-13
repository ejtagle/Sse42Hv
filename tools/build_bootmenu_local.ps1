# Local build of the two boot-menu UEFI applications, mirroring
# .github/scripts/build-bootmenu.ps1 but without its PATH sanity checks (they
# look for msys make/nasm, which this checkout does not need for an X64
# CLANGPDB UEFI application).
#
#   powershell -ExecutionPolicy Bypass -File tools\build_bootmenu_local.ps1

param(
    [string]$EdkRoot = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\edkenv\edk2",
    [string]$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path,
    [string]$OutDir = "out/gfxmenu",
    [string]$Target = "RELEASE",
    [string]$Toolchain = "CLANGPDB",
    [string]$ExtraDefines = "",
    #
    # Private package name.  Other local builds (tools/build_hw.ps1,
    # .github/scripts/prepare-ovmf.ps1) stage - and WIPE - edk2/Sse42Hv while
    # they run, which deletes this staging area in the middle of the build.
    # Pass a private name to build next to them instead of on top of them.
    #
    [string]$PackageName = "Sse42Hv"
)

$ErrorActionPreference = "Stop"
#
# -OutDir may be absolute (tools/capture_screens.py passes an absolute path) or
# relative to the repo root (the default).  Join-Path does NOT handle an
# absolute child: it concatenates, producing "C:\repo\C:\repo\out\..." and
# New-Item then fails with "the provided path format is not supported" - which
# is how the first operator-rig run of the two-disk arm failed.
#
if ($OutDir -notmatch '^[A-Za-z]:[\\/]|^\\\\|^/') {
    $OutDir = Join-Path $RepoRoot $OutDir
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$pkg = Join-Path $EdkRoot $PackageName
New-Item -ItemType Directory -Force -Path (Join-Path $pkg "Sse42HvDxe") | Out-Null
Copy-Item (Join-Path $RepoRoot "Sse42HvDxe.dec") (Join-Path $pkg "Sse42HvDxe") -Force

$menuSrc = Join-Path (Join-Path (Join-Path $RepoRoot "hw") "release") "bootmenu"
$menuDst = Join-Path $pkg "BootMenu"
New-Item -ItemType Directory -Force -Path $menuDst | Out-Null
Get-ChildItem $menuSrc -File -Recurse | Where-Object { $_.Extension -in ".c", ".h", ".inf", ".dsc" } |
    ForEach-Object { Copy-Item $_.FullName $menuDst -Force }

#
# The installer (scan / install / verify / repair) lives in hw/install: its C
# sources are compiled into this application, and the two generated headers
# carry the exact stage-1 and ESP boot-sector bytes it writes.  .github/scripts/
# build-bootmenu.ps1 stages the same tree; without it the INF lists
# Sse42HvInstall.c and EDK II fails with "File/directory not found in
# workspace" - which is what happened to this helper until 2026-12-08.
#
$installSrc = Join-Path (Join-Path $RepoRoot "hw") "install"
if (-not (Test-Path $installSrc)) { throw "missing installer source tree: $installSrc" }
Get-ChildItem $installSrc -File -Recurse -Include *.c, *.h |
    ForEach-Object { Copy-Item $_.FullName $menuDst -Force }

#
# The VT-x/AMD-V auto-enable reader and analyser live in hw/bios and are
# staged flat by .github/scripts/build-bootmenu.ps1; the INF lists them, so a
# local build without this copy fails with "File/directory not found in
# workspace" before compiling anything.
#
$biosSrc = Join-Path (Join-Path $RepoRoot "hw") "bios"
foreach ($name in @("vtx_types.h", "vtx_rom_read.c", "vtx_rom_read.h",
                    "vtx_rom_analyse.c", "vtx_rom_analyse.h")) {
    Copy-Item (Join-Path $biosSrc $name) $menuDst -Force
}

foreach ($shared in @("hw/gfx/Sse42HvGfxProtocol.h", "hw/gfx/Sse42HvGfxDraw.c", "hw/gfx/Sse42HvGfxDraw.h",
                      "hw/gfx/Sse42HvGfxVideo.c", "hw/gfx/Sse42HvGfxVideo.h",
                      "hw/gfx/Sse42HvGfxFont.h", "hw/platform/Sse42HvRefusal.h", "hw/platform/Sse42HvVersion.h",
                      "hw/cpuid/Sse42HvCpuidEvidence.h")) {
    Copy-Item (Join-Path $RepoRoot $shared) $menuDst -Force
}

#
#
# Re-root every package reference (Sse42Hv/ -> <PackageName>/) in the staged
# INF/DSC, the same way tools/build_hw.ps1 does for its private package.
#
if ($PackageName -ne 'Sse42Hv') {
    foreach ($f in @(Get-ChildItem $menuDst -File | Where-Object { $_.Extension -in ".inf", ".dsc" })) {
        $x = [System.IO.File]::ReadAllText($f.FullName)
        if ($x.Contains('Sse42Hv/')) {
            [System.IO.File]::WriteAllText($f.FullName, $x.Replace('Sse42Hv/', "$PackageName/"))
        }
    }
}

#
# TEST ONLY defines (e.g. -DSSE42HV_BOOTMENU_SCREENSHOT=1 for the capture hook,
# or -DSSE42HV_BOOTMENU_MAX_WIDTH=800u -DSSE42HV_BOOTMENU_MAX_HEIGHT=600u to
# force the 800x600 layout) are applied to the STAGED sources only: neither the
# committed INF nor any committed .c ever carries them.
#
# They are injected as #define lines rather than as compiler flags on purpose.
# Adding a CLANGPDB entry to the INF's [BuildOptions] *replaces* the toolchain's
# default flag set for every source of that module, which drops this tree's
# -Wno-unused-but-set-variable / -Wno-unsequenced suppressions and turns the
# untouched vendored picojpeg into -Werror failures.  A #define at the top of a
# staged .c does exactly what -DNAME=VALUE would do to that file and nothing
# else.
#
if ($ExtraDefines -ne "") {
    $defines = @()
    foreach ($token in ($ExtraDefines -split '\s+' | Where-Object { $_ -like '-D*' })) {
        $name, $value = ($token.Substring(2) -split '=', 2)
        if ($value -eq $null -or $value -eq "") { $value = "1" }
        $defines += "#define $name $value"
    }
    if ($defines.Count -gt 0) {
        $block = ($defines -join "`n") + "`n"
        foreach ($f in @(Get-ChildItem $menuDst -File -Filter "*.c")) {
            $x = [System.IO.File]::ReadAllText($f.FullName)
            [System.IO.File]::WriteAllText($f.FullName, $block + $x)
        }
        Write-Output ("staged source defines: " + ($defines -join ' '))
    }
}

foreach ($tree in @("hw/fonts/gfxdecode", "hw/fonts/data", "hw/fonts/picojpeg")) {
    Get-ChildItem (Join-Path $RepoRoot $tree) -File -Filter "*.h" |
        ForEach-Object { Copy-Item $_.FullName $menuDst -Force }
    Get-ChildItem (Join-Path $RepoRoot $tree) -File -Filter "*.c" |
        ForEach-Object { Copy-Item $_.FullName $menuDst -Force }
}

$commit = "unversioned"
try {
    $rev = (& git -C $RepoRoot rev-parse --short HEAD 2>$null)
    if ($LASTEXITCODE -eq 0 -and $rev) { $commit = ($rev | Select-Object -First 1).Trim() }
} catch { }
@(
    "/** @file",
    "  GENERATED by tools/build_bootmenu_local.ps1 - do not edit.",
    "  The build identity of this .efi: the commit it was built from.",
    "**/",
    "#ifndef SSE42HV_BUILD_ID_H_",
    "#define SSE42HV_BUILD_ID_H_",
    "#define SSE42HV_BUILD_COMMIT ""$commit""",
    "#endif"
) | Set-Content -Path (Join-Path $menuDst "Sse42HvBuildId.h") -Encoding ascii

$env:WORKSPACE       = $EdkRoot
$env:EDK_TOOLS_PATH  = Join-Path $EdkRoot "BaseTools"
$env:BASE_TOOLS_PATH = Join-Path $EdkRoot "BaseTools"
$env:CONF_PATH       = Join-Path $EdkRoot "Conf"
$env:PYTHON_COMMAND  = "python"
$env:PYTHONPATH      = Join-Path $EdkRoot "BaseTools\Source\Python"
$env:EDK_NO_MP       = "1"
#
# EDK II shells out to `make` for every module.  This host's GNU make is the
# one shipped with VisualGDB and it is NOT on the default PATH (tools/
# build_efi.ps1 and tools/build_hw.ps1 add it for the same reason); without it
# build.py reports only "error 7000: Failed to execute command ... make tbuild"
# for every module in about two seconds, which reads like a compiler problem.
#
$makeDir = "C:\Program Files (x86)\Sysprogs\VisualGDB"
if ((Test-Path (Join-Path $makeDir "make.exe")) -and
    -not (Get-Command make.exe -ErrorAction SilentlyContinue)) {
    $env:PATH = $makeDir + [System.IO.Path]::PathSeparator + $env:PATH
}
if (-not (Get-Command make.exe -ErrorAction SilentlyContinue)) {
    throw "GNU make not found: install it or put make.exe on PATH (see tools/build_efi.ps1)"
}
#
# EDK II assembles BaseLib with nasm.  The private toolchain layout puts it in
# <repo>\tools\nasm-3.02, but on this host the unpacked nasm lives one level up
# (the workspace root) and the repo's tools/ tree only exists when a build tree
# was unpacked inside the checkout.  Look in both before failing.
#
$nasm = @(
    (Join-Path $RepoRoot "tools\nasm-3.02"),
    (Join-Path (Split-Path -Parent $RepoRoot) "tools\nasm-3.02"),
    (Join-Path (Split-Path -Parent (Split-Path -Parent $RepoRoot)) "tools\nasm-3.02")
) | Where-Object { Test-Path (Join-Path $_ "nasm.exe") } | Select-Object -First 1
if ($nasm) {
    $env:PATH = $nasm + [System.IO.Path]::PathSeparator + $env:PATH
}
if (-not (Get-Command nasm.exe -ErrorAction SilentlyContinue)) {
    throw "nasm not found: expected tools\nasm-3.02\nasm.exe (repo or workspace root) or nasm.exe on PATH"
}
$env:PATH = @(
    (Join-Path $EdkRoot "BaseTools\Bin\Win32"),
    (Join-Path $EdkRoot "BaseTools\BinWrappers\WindowsLike"),
    "C:\Program Files\LLVM\bin",
    $env:PATH
) -join [System.IO.Path]::PathSeparator

$buildScript = Join-Path $EdkRoot "BaseTools\Source\Python\build\build.py"
$buildArgs = @("-u", $buildScript, "-p", "$PackageName/BootMenu/Sse42HvBootMenu.dsc",
               "-a", "X64", "-t", $Toolchain, "-b", $Target, "-n", "2")

$log = Join-Path $OutDir "build_bootmenu.log"
Write-Output "=== building the boot menu ($Target, $Toolchain) $ExtraDefines ==="
Push-Location $EdkRoot
$saved = $ErrorActionPreference
$ErrorActionPreference = "Continue"
$output = & python @buildArgs 2>&1
$rc = $LASTEXITCODE
$ErrorActionPreference = $saved
Pop-Location
$output | Set-Content -Path $log -Encoding utf8
Write-Output ("boot menu build rc={0} log={1}" -f $rc, $log)

$buildDir = Join-Path $EdkRoot "Build/Sse42HvBootUsb/${Target}_${Toolchain}/X64"
foreach ($name in @("Sse42HvBootMenu", "Sse42HvProbePayload")) {
    $src = Join-Path $buildDir "$name.efi"
    if (-not (Test-Path $src)) {
        Write-Output "MISSING: $src"
        Get-Content $log -Tail 30
        exit 1
    }
    Copy-Item $src (Join-Path $OutDir "$name.efi") -Force
    $hash = (Get-FileHash (Join-Path $OutDir "$name.efi") -Algorithm SHA256).Hash
    Write-Output ("{0}.efi: {1} B sha256={2}" -f $name, (Get-Item (Join-Path $OutDir "$name.efi")).Length, $hash)
}

$warnings = @(Select-String -Path $log -Pattern 'warning:|warning C[0-9]+' -ErrorAction SilentlyContinue)
Write-Output ("warnings: {0}" -f $warnings.Count)
$warnings | Select-Object -First 12 | ForEach-Object { Write-Output ("  " + $_.Line.Trim()) }
if ($rc -ne 0) { exit 1 }
