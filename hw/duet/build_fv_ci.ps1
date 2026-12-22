<#
.SYNOPSIS
    Build the DUET firmware volume (and loader) from the thirteen-patch series
    with a self-contained toolchain, so CI can rebuild the binary the release
    image ships instead of trusting the committed blob.

.DESCRIPTION
    This is the scripted form of the manual recipe in hw/duet/README.md.  It
    needs only what the windows-2022 runner already has (a Visual Studio
    installation that contains the v142 / MSVC 14.29 toolset), plus Python 2.7
    and NASM 3.02 (installed by the workflow):

      1. create Conf/ from BaseTools/Conf/*.template and point the VS2015x86
         toolchain at the discovered MSVC 14.29 and Windows SDK paths (the
         upstream template assumes a VS2015-era Vc\bin layout);
      2. build the 201808 BaseTools C tools from source with /WX removed
         (the old headers warn with modern MSVC) and with Pccts' antlr/dlg
         built first;
      3. provide the Trim and GenFds Python entry points that the frozen
         BaseTools would have provided (cx_Freeze is not used here);
      4. run BaseTools/Source/Python/build/build.py with Python 2.7 - it
         compiles the modules, runs GenFds and PostBuild.

    The resulting DUETEFIMAINFV.Fv is compared with the committed blob's
    hash; the loader (Efildr20) is copied out as well but is not required to
    match byte-for-byte because PostBuild embeds the standalone DxeCore.efi /
    DxeIpl.efi through the LZMA tool and those PE images carry the absolute
    edk2 source path in their debug records - the *firmware volume* is the
    reproducible artifact.  The loader is still validated structurally: the
    build fails unless DxeCore.efi exists, Efildr20Pure fits under the
    page-table offset GenPage was built with, and Efildr20 is exactly
    offset + 0x6000 bytes.

.PARAMETER EdkRoot
    A clean edk2-stable201808 (cb5f4f45) checkout with hw/duet/patches applied.

.PARAMETER Python
    Path to python.exe, version 2.7 (the 201808 GenFds/PostBuild are Python 2).

.PARAMETER NasmDir
    Directory containing nasm.exe (3.02; the tree's build_rule uses "nasm").

.PARAMETER OutDir
    Directory for the built FV, loader, logs and a SHA256SUMS file.

.PARAMETER VsInstall
    Optional Visual Studio installation root.  Detected with vswhere by the
    v142 component, then 14.29 under the default installations.

.PARAMETER ExpectedFvSha256
    The committed FV hash.  The script fails if the rebuilt FV differs.

.EXAMPLE
    .\build_fv_ci.ps1 -EdkRoot C:\edk2 -Python C:\Python27\python.exe `
        -NasmDir C:\nasm -OutDir out\duet-fv
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$EdkRoot,
    [Parameter(Mandatory = $true)][string]$Python,
    [Parameter(Mandatory = $true)][string]$NasmDir,
    [Parameter(Mandatory = $true)][string]$OutDir,
    [string]$VsInstall = "",
    [string]$ExpectedFvSha256 = "745AD0476CEFAD627F1729CE938E8C9F1CDAC6CE499BA9F3097470FBBC3130D3",
    [string]$BuildTarget = "RELEASE",
    [string]$ToolChain = "VS2015x86"
)

$ErrorActionPreference = "Stop"
$EdkRoot = (Resolve-Path $EdkRoot).Path
$OutDir = [System.IO.Path]::GetFullPath($OutDir)
New-Item -ItemType Directory -Path $OutDir -Force | Out-Null
$log = Join-Path $OutDir "build-duet-fv.log"
Set-Content -Path $log -Value "build_fv_ci: $(Get-Date -Format o)" -Encoding ascii

# A failed run must not leave a previous run's accepted pair behind.  The
# artifacts below are written only after every check passes.
foreach ($stale in @("DUETEFIMAINFV.Fv", "Efildr20", "Efildr20Pure", "SHA256SUMS")) {
    Remove-Item (Join-Path $OutDir $stale) -Force -ErrorAction SilentlyContinue
}

function Write-Log([string]$text) {
    Write-Host $text
    Add-Content -Path $log -Value $text -Encoding ascii
}

function Find-Msvc142([string]$root) {
    $tools = Join-Path $root "VC\Tools\MSVC"
    if (-not (Test-Path $tools)) { return $null }
    $candidate = Get-ChildItem $tools -Directory |
        Where-Object { $_.Name -like "14.29.*" } |
        Sort-Object Name | Select-Object -Last 1
    if ($candidate) { return $candidate.FullName }
    return $null
}

# --- locate Visual Studio with the v142 toolset -----------------------------
$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
if (-not $VsInstall) {
    if (Test-Path $vswhere) {
        $found = & $vswhere -products * -latest `
            -requires Microsoft.VisualStudio.ComponentGroup.VC.Tools.142.x86.x64 `
            -property installationPath 2>$null
        if ($found) { $VsInstall = ($found | Select-Object -First 1).Trim() }
    }
    if (-not $VsInstall) {
        foreach ($candidate in @(
            "C:\Program Files\Microsoft Visual Studio\2022\Enterprise",
            "C:\Program Files\Microsoft Visual Studio\2022\Professional",
            "C:\Program Files\Microsoft Visual Studio\2022\Community",
            "C:\Program Files\Microsoft Visual Studio\2022\BuildTools",
            "C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools",
            "C:\Program Files (x86)\Microsoft Visual Studio\2019\Enterprise"
        )) {
            if ((Test-Path $candidate) -and (Find-Msvc142 $candidate)) { $VsInstall = $candidate; break }
        }
    }
}
if (-not $VsInstall) { throw "No Visual Studio with MSVC 14.29 (v142) found; pass -VsInstall" }
$VsInstall = (Resolve-Path $VsInstall).Path
$vcvars = Join-Path $VsInstall "VC\Auxiliary\Build\vcvarsall.bat"
if (-not (Test-Path $vcvars)) { throw "vcvarsall.bat not found under $VsInstall" }
$msvc = Find-Msvc142 $VsInstall
if (-not $msvc) { throw "MSVC 14.29 not found under $VsInstall\VC\Tools\MSVC" }
$binX86 = Join-Path $msvc "bin\Hostx86\x86"
$binX64 = Join-Path $msvc "bin\Hostx64\x64"
$vcvarsVer = ((Split-Path $msvc -Leaf) -split '\.')[0..1] -join '.'
if (-not (Test-Path (Join-Path $binX86 "cl.exe"))) { throw "cl.exe not found in $binX86" }

# --- locate rc.exe from the newest installed Windows 10/11 SDK --------------
$sdkBin = $null
$sdkRoot = Join-Path ${env:ProgramFiles(x86)} "Windows Kits\10\bin"
if (Test-Path $sdkRoot) {
    $sdk = Get-ChildItem $sdkRoot -Directory |
        Where-Object { $_.Name -match '^10\.' -and (Test-Path (Join-Path $_.FullName "x64\rc.exe")) } |
        Sort-Object { [version]($_.Name -replace '[^0-9.]', '') } | Select-Object -Last 1
    if ($sdk) { $sdkBin = Join-Path $sdk.FullName "x64\rc.exe" }
}
if (-not $sdkBin) { throw "rc.exe not found under $sdkRoot" }

Write-Log "VS:        $VsInstall"
Write-Log "MSVC:      $msvc"
Write-Log "RC:        $sdkBin"
Write-Log "Python:    $Python"
Write-Log "NASM dir:  $NasmDir"
Write-Log "EdkRoot:   $EdkRoot"

$python = (Resolve-Path $Python).Path
$nasm = (Resolve-Path $NasmDir).Path
$env:WORKSPACE = $EdkRoot
$env:EDK_TOOLS_PATH = Join-Path $EdkRoot "BaseTools"
$env:EDK_TOOLS_BIN = Join-Path $EdkRoot "BaseTools\Bin\Win32"
$env:BASE_TOOLS_PATH = $env:EDK_TOOLS_PATH
$env:PYTHONPATH = Join-Path $EdkRoot "BaseTools\Source\Python"
$env:PATH = "$nasm;$env:EDK_TOOLS_BIN;$($python | Split-Path);$env:PATH"
$env:CL = ""
$env:_CL_ = ""
# The build's nmake/cl steps write compiler intermediates into TMP/TEMP; give
# them a private directory (a shared or non-writable %TEMP% makes cl fail with
# C1083 "_CL_... Permission denied").
$tempDir = Join-Path $OutDir "tmp"
New-Item -ItemType Directory -Path $tempDir -Force | Out-Null
$env:TMP = $tempDir
$env:TEMP = $tempDir

# --- Conf/ from the templates ----------------------------------------------
$conf = Join-Path $EdkRoot "Conf"
New-Item -ItemType Directory -Path $conf -Force | Out-Null
foreach ($name in @("target", "tools_def", "build_rule")) {
    $src = Join-Path $EdkRoot "BaseTools\Conf\$name.template"
    $dst = Join-Path $conf "$name.txt"
    if (-not (Test-Path $dst)) { Copy-Item $src $dst }
}
$toolsDef = Join-Path $conf "tools_def.txt"
$text = [System.IO.File]::ReadAllText($toolsDef)
$text = $text -replace '(?m)^DEFINE VS2015x86_BIN\s*=.*$', "DEFINE VS2015x86_BIN    = $binX86"
$text = $text -replace '(?m)^DEFINE VS2015x86_DLL\s*=.*$', "DEFINE VS2015x86_DLL    = $(Join-Path $VsInstall 'Common7\IDE');$binX86"
$text = $text -replace '(?m)^DEFINE VS2015x86_BINX64\s*=.*$', "DEFINE VS2015x86_BINX64 = $binX64"
$text = $text -replace '(?m)^\*_VS2015x86_\*_RC_PATH\s*=.*$', "*_VS2015x86_*_RC_PATH         = $sdkBin"
[System.IO.File]::WriteAllText($toolsDef, $text)

# --- the two BaseTools fixes the 2018 sources need on modern MSVC -----------
$msCommon = Join-Path $EdkRoot "BaseTools\Source\C\Makefiles\ms.common"
$text = [System.IO.File]::ReadAllText($msCommon)
if ($text -match '/W4 /WX') { [System.IO.File]::WriteAllText($msCommon, $text.Replace('/W4 /WX', '/W4')) }
$vfrMake = Join-Path $EdkRoot "BaseTools\Source\C\VfrCompile\Makefile"
$text = [System.IO.File]::ReadAllText($vfrMake)
if ($text -match ' /WX') { [System.IO.File]::WriteAllText($vfrMake, $text.Replace(' /WX', '')) }

function Invoke-Cmd([string]$name, [string]$body) {
    $path = Join-Path $OutDir "$name.cmd"
    Set-Content -Path $path -Value ("@echo off`r`n" + $body + "`r`nexit /b %ERRORLEVEL%") -Encoding ascii
    Write-Log "--- $name"
    $out = & cmd.exe /c "`"$path`" 2>&1"
    $out | ForEach-Object { Write-Log $_ }
    if ($LASTEXITCODE -ne 0) { throw "$name failed with exit code $LASTEXITCODE (log: $log)" }
    return $LASTEXITCODE
}

# --- BaseTools C tools ------------------------------------------------------
if (-not (Test-Path (Join-Path $env:EDK_TOOLS_BIN "GenFw.exe"))) {
    Invoke-Cmd "build-basetools" @"
call "$vcvars" x86 -vcvars_ver=$vcvarsVer
if errorlevel 1 exit /b 91
set WORKSPACE=$EdkRoot
set EDK_TOOLS_PATH=$($env:EDK_TOOLS_PATH)
set EDK_TOOLS_BIN=$($env:EDK_TOOLS_BIN)
set BASE_TOOLS_PATH=$($env:BASE_TOOLS_PATH)
set PATH=$nasm;$($env:EDK_TOOLS_BIN);$($python | Split-Path);%PATH%
set TMP=$tempDir
set TEMP=$tempDir
cd /d "$($env:BASE_TOOLS_PATH)\Source\C\VfrCompile\Pccts"
nmake /nologo
if errorlevel 1 exit /b 92
cd /d "$($env:BASE_TOOLS_PATH)\Source\C"
nmake /nologo
if errorlevel 1 exit /b 93
"@
}

# --- Python entry points the frozen BaseTools would provide -----------------
$trim = Join-Path $EdkRoot "BaseTools\Source\Python\Trim\Trim.py"
$trimBat = "@echo off`r`n`"$python`" `"$trim`" %*`r`n"
[System.IO.File]::WriteAllText((Join-Path $env:EDK_TOOLS_BIN "Trim.bat"), $trimBat)
$genfdsBat = "@echo off`r`nset PYTHONPATH=$($env:PYTHONPATH)`r`n`"$python`" -m GenFds.GenFds %*`r`n"
[System.IO.File]::WriteAllText((Join-Path $env:EDK_TOOLS_BIN "GenFds.bat"), $genfdsBat)

# --- the DUET build ---------------------------------------------------------
Remove-Item -Recurse -Force (Join-Path $EdkRoot "Build\DuetPkgX64\$($BuildTarget)_$ToolChain") -ErrorAction SilentlyContinue
Invoke-Cmd "build-duet" @"
call "$vcvars" x86_amd64 -vcvars_ver=$vcvarsVer
if errorlevel 1 exit /b 91
set WORKSPACE=$EdkRoot
set EDK_TOOLS_PATH=$($env:EDK_TOOLS_PATH)
set EDK_TOOLS_BIN=$($env:EDK_TOOLS_BIN)
set BASE_TOOLS_PATH=$($env:BASE_TOOLS_PATH)
set PYTHONPATH=$($env:PYTHONPATH)
set PATH=$nasm;$($env:EDK_TOOLS_BIN);$($python | Split-Path);%PATH%
set TMP=$tempDir
set TEMP=$tempDir
cd /d "$EdkRoot"
"$python" BaseTools\Source\Python\build\build.py -p DuetPkg\DuetPkgX64.dsc -a X64 -t $ToolChain -b $BuildTarget -n 4
if errorlevel 1 exit /b 94
"@

$fvDir = Join-Path $EdkRoot "Build\DuetPkgX64\$($BuildTarget)_$ToolChain\FV"
$buildDir = Split-Path $fvDir -Parent
$fv = Join-Path $fvDir "DUETEFIMAINFV.Fv"
$efildr = Join-Path $fvDir "Efildr20"
$pure = Join-Path $fvDir "Efildr20Pure"
$dxeCore = Join-Path $buildDir "X64\DxeCore.efi"
if (-not (Test-Path $fv)) { throw "build did not produce $fv" }
if (-not (Test-Path $efildr)) { throw "build did not produce $efildr" }

#
# PostBuild's exit status is not the whole contract.  The stock script had no
# `if errorlevel` after any of its steps, so it returned the status of its
# last command (GenPage) even when LzmaCompress and EfiLdrImage had failed on
# a missing DxeCore.efi; it then left Efildr20Pure = 36,970 B and padded
# Efildr20 to *exactly* the shipped 495,616 B, which is why that hole passed
# every earlier gate.  Patch 0005 now makes PostBuild fail at the first broken
# step; the checks below make this script refuse a malformed loader even if a
# future PostBuild regresses.  The FV hash further down pins the volume; these
# three checks pin the wrapper that carries it.
#
if (-not (Test-Path $dxeCore)) {
    throw ("DxeCore.efi was not produced ($dxeCore); PostBuild cannot build " +
           "Efildr20 - the loader would be truncated")
}
if (-not (Test-Path $pure)) { throw "PostBuild produced no $pure" }

# Patch 0011 sets GenPage's compiled-in page-table file offset.  Read it from
# the patched source instead of duplicating the constant here.
$genPageC = Join-Path $EdkRoot "BaseTools\Source\C\GenPage\GenPage.c"
$pageOffsetMatch = [regex]::Match(
    (Get-Content $genPageC -Raw),
    '#define\s+EFI_PAGE_BASE_OFFSET_IN_LDR\s+0x([0-9A-Fa-f]+)')
if (-not $pageOffsetMatch.Success) {
    throw "EFI_PAGE_BASE_OFFSET_IN_LDR not found in $genPageC"
}
$pageOffset = [Convert]::ToUInt32($pageOffsetMatch.Groups[1].Value, 16)
$pureBytes = (Get-Item $pure).Length
if ($pureBytes -gt $pageOffset) {
    throw (("Efildr20Pure is 0x{0:X} ({1} B), past the page-table offset " +
            "0x{2:X}; the loader is truncated or the page-table offset is " +
            "stale") -f $pureBytes, $pureBytes, $pageOffset)
}
$expectedEfildr = [int64]$pageOffset + 0x6000
$efiBytes = (Get-Item $efildr).Length
if ($efiBytes -ne $expectedEfildr) {
    throw (("Efildr20 is 0x{0:X} ({1} B), expected 0x{2:X} ({3} B) = " +
            "page-table offset 0x{4:X} + 0x6000 table") -f `
           $efiBytes, $efiBytes, $expectedEfildr, $expectedEfildr, $pageOffset)
}
Write-Log (("loader envelope check: Efildr20Pure 0x{0:X} ({1} B) fits under " +
            "the 0x{2:X} page-table offset; Efildr20 0x{3:X} ({4} B)") -f `
           $pureBytes, $pureBytes, $pageOffset, $efiBytes, $efiBytes)

$fvHash = (Get-FileHash $fv -Algorithm SHA256).Hash
$efildrHash = (Get-FileHash $efildr -Algorithm SHA256).Hash
$pureHash = (Get-FileHash $pure -Algorithm SHA256).Hash
Write-Log ("FV        {0} {1}" -f $fvHash, (Get-Item $fv).Length)
Write-Log ("Efildr20  {0} {1} (Pure {2})" -f $efildrHash, (Get-Item $efildr).Length, $pureBytes)
Write-Log ("Efildr20Pure {0} {1}" -f $pureHash, $pureBytes)

# Publish the rebuilt pair before the pin comparison below.  The re-pin workflow
# needs the bytes when a patch series legitimately changes the volume, and the
# job is red either way; the gate semantics are unchanged - a mismatch still
# throws here, after the copy.  hw/blobs/SHA256SUMS pins all three files, so the
# artifact's SHA256SUMS carries Pure too.
Copy-Item $fv (Join-Path $OutDir "DUETEFIMAINFV.Fv") -Force
Copy-Item $efildr (Join-Path $OutDir "Efildr20") -Force
Copy-Item $pure (Join-Path $OutDir "Efildr20Pure") -Force
@(
    "$fvHash  DUETEFIMAINFV.Fv",
    "$efildrHash  Efildr20",
    "$pureHash  Efildr20Pure"
) | Set-Content (Join-Path $OutDir "SHA256SUMS") -Encoding ascii

if ($fvHash -ne $ExpectedFvSha256) {
    throw "rebuilt FV is $fvHash, expected $ExpectedFvSha256 - the patch series no longer reproduces the shipped volume"
}
Write-Log "DUET FV REPRODUCED: $fvHash"
