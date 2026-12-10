<#
.SYNOPSIS
    Build a DIAGNOSTIC-ONLY DUET firmware volume that contains the native USB
    stack (UHCI + EHCI + UsbBus + UsbMassStorage + UsbKb) plus UsbDiagDxe, so
    the enumeration question can be answered on a machine that enumerated no
    volume.

.DESCRIPTION
    This script does NOT change the shipped firmware volume.  It derives a
    platform variant from the patched DuetPkg tree:

      * DuetPkg.fdf      -> DuetPkg/DuetPkgUsbDiag.fdf
      * DuetPkgX64.dsc   -> DuetPkg/DuetPkgX64UsbDiag.dsc

    and adds only what the diagnosis needs:

      * the native USB host controllers (UhciDxe, EhciDxe), UsbBusDxe,
        UsbMassStorageDxe and UsbKbDxe, and UsbDiagDxe;
      * PcdTurnOffUsbLegacySupport = TRUE, inherited from the platform DSC
        (patch 0009), never added by this script: the UEFI-owned-controller
        handshake is part of what is being measured, and a volume built
        without the PCD would silently measure the wrong thing;
      * the INT13 BlockIo driver stays exactly where it is: it is the fallback
        and the boot path the board already proved.

    Everything else is the shipped configuration, so the difference between the
    two volumes is the USB stack and the diagnostic.

    Same toolchain as hw/duet/build_fv_ci.ps1: MSVC 14.29 through the
    VS2015x86 toolchain, the 201808 BaseTools, and Python 2.7 for build.py
    (which runs GenFds in process).

.PARAMETER EdkRoot
    The edk2-stable201808 checkout with hw/duet/patches applied (a scratch
    copy: this script writes DuetPkg/DuetPkgUsbDiag.fdf, the .dsc and
    DuetPkg/UsbDiagDxe into it).

.PARAMETER Py27
    python.exe, version 2.7.

.PARAMETER BtDir
    The 201808 BaseTools binaries (GenFfs, GenFw, EfiLdrImage, GenPage,
    LzmaCompress...).  EDK_TOOLS_BIN is pointed here.

.PARAMETER OutDir
    Where the built FV, Efildr20 and a JSON/SHA256SUMS summary are copied.

.PARAMETER SeedBootOrder
    Compile UsbDiagDxe with USB_DIAG_SEED_BOOTORDER=1: it writes a one-entry
    BootOrder variable before BDS runs.  This is the A/B fixture that makes
    the pre-0006 BDS ("connect all only when BootOrder is absent") take its
    skip path.  Never use it for an image handed to an operator.

.PARAMETER PreFixedBds
    Revert patch 0006's unconditional BdsLibConnectAll() in BdsDxe (the
    pre-2026-12-06 behaviour).  Only for the A/B reproduction.

.PARAMETER LegacyPcdOff
    Delete the PcdTurnOffUsbLegacySupport section from the generated variant
    DSC.  This reproduces the pre-patch-0009 tree where the handoff was
    compiled out; it exists so the before/after behaviour can be measured in
    Bochs.  Never use it for an image handed to an operator.  Without this
    switch the script REQUIRES the platform DSC to set the PCD and fails if it
    does not.

.PARAMETER ClearLegacy
    Compile USB_DIAG_CLEAR_LEGACY=1: on every sample the diagnostic clears the
    EHCI USBLEGSUP / UHCI emulation register of a controller no UEFI driver has
    bound yet, erasing the state the BIOS/SeaBIOS left behind.  With
    -LegacyPcdOff vs the default build this is the A/B that shows the handoff
    in Bochs (Bochs's SeaBIOS claims the controller itself, so without the
    clear both builds read the same register).  It must never be used for an
    image handed to an operator: clearing the state would hide the BIOS
    ownership the operator is photographing.

.PARAMETER NoBuild
    Skip "build" and only re-run GenFds + PostBuild (after a module edit that
    does not need recompilation, or to re-assemble an existing build tree).

.PARAMETER PageTableOffset
    The loader page-table file offset for this diagnostic variant.  The
    shipped 13-patch loader hard-codes 0x73000 in GenPage.c and in the three
    boot stubs (St16_64.com/St32_64.com/Start64.com); the 17-block diagnostic
    FV makes Efildr20Pure larger than that, so PostBuild would refuse to place
    the table.  This script rewrites those constants IN THE SCRATCH TREE ONLY
    (the shipped patches, FV and loader blobs are untouched) and passes the
    matching -f/-b pair to GenPage.  offset must leave the 0x6000-byte table
    (placed at offset+0x20000) below 0xA0000.  Default 0x78000, which leaves
    the table ending at 0x9E000 and ~14 KiB of pure-loader headroom.

.EXAMPLE
    .\build_usb_diag.ps1 -EdkRoot E:\dsh-usbnative\edk2 `
        -Py27 E:\dsh-usbnative\py27\python.exe `
        -BtDir E:\dsh-usbnative\bt32 -NasmDir E:\dsh-usbnative\ `
        -PageTableOffset 0x78000 -OutDir E:\dsh-usbnative\out\usbdiag

SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
SPDX-License-Identifier: BSD-2-Clause-Patent
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$EdkRoot,
    [Parameter(Mandatory = $true)][string]$Py27,
    [Parameter(Mandatory = $true)][string]$BtDir,
    [Parameter(Mandatory = $true)][string]$OutDir,
    [string]$VsInstall = "C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools",
    [string]$NasmDir = "",
    [string]$PageTableOffset = "0x78000",
    [switch]$SeedBootOrder,
    [switch]$PreFixedBds,
    [switch]$NoInt13,
    [switch]$LegacyPcdOff,
    [switch]$ClearLegacy,
    [switch]$NoBuild
)

$ErrorActionPreference = "Stop"
$repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)   # hw/duet -> repo root
$edk = (Resolve-Path $EdkRoot).Path
$out = [System.IO.Path]::GetFullPath($OutDir)
$py = (Resolve-Path $Py27).Path
$bt = (Resolve-Path $BtDir).Path
$tmp = Join-Path $out "tmp"
New-Item -ItemType Directory -Force -Path $out, $tmp | Out-Null
$log = Join-Path $out "build-usbdiag.log"
Set-Content -Path $log -Value "build_usb_diag: $(Get-Date -Format o)" -Encoding ascii

#
# Loader envelope.  The shipped 13-patch loader places the boot page table at
# file offset 0x73000 (Patch 0011: GenPage.c + the St16_64.com/St32_64.com/
# Start64.com immediates).  The 17-block diagnostic FV compresses to an
# Efildr20Pure larger than that, so the diagnostic variant needs its own
# offset.  Everything below edits the SCRATCH TREE ONLY; the shipped patch,
# FV and blob are never touched.
#
if ($PageTableOffset -notmatch '^(0[xX])?[0-9A-Fa-f]{1,8}$') {
    throw "-PageTableOffset '$PageTableOffset' is not a hex value (e.g. 0x78000)"
}
$pageOffset = [Convert]::ToUInt32(($PageTableOffset -replace '^0[xX]', ''), 16)
$pageBase = $pageOffset + 0x20000          # GenPage: EFI_PAGE_BASE_ADDRESS
$pageTableEnd = $pageBase + 0x6000         # 6 x 4 KiB identity-mapping tables
if ($pageOffset -lt 0x40000) {
    throw ("-PageTableOffset 0x{0:X} would overwrite the loader body" -f $pageOffset)
}
if ($pageTableEnd -gt 0xA0000) {
    throw (("-PageTableOffset 0x{0:X} puts the page table end at 0x{1:X}, " +
            "past the 0xA0000 VGA/EBDA hole") -f $pageOffset, $pageTableEnd)
}

function Write-Log([string]$text) {
    Write-Host $text
    Add-Content -Path $log -Value $text -Encoding ascii
}

function Invoke-Cmd([string]$name, [string]$body) {
    $path = Join-Path $out "$name.cmd"
    Set-Content -Path $path -Value ("@echo off`r`n" + $body + "`r`nexit /b %ERRORLEVEL%") -Encoding ascii
    Write-Log "--- $name"
    $outLines = & cmd.exe /c "`"$path`" 2>&1"
    $outLines | ForEach-Object { Write-Log $_ }
    return $LASTEXITCODE
}

Write-Log (("loader envelope: page table file offset 0x{0:X5}, runtime base " +
            "0x{1:X5}, table end 0x{2:X5} (below 0xA0000)") -f `
           $pageOffset, $pageBase, $pageTableEnd)

# --- the diagnostic module and the two variant platform files ---------------
$diagSrc = Join-Path $repo "hw\duet\diag\UsbDiagDxe"
if (-not (Test-Path (Join-Path $diagSrc "UsbDiagDxe.inf"))) { throw "missing $diagSrc" }
$diagDst = Join-Path $edk "DuetPkg\UsbDiagDxe"
New-Item -ItemType Directory -Force -Path $diagDst | Out-Null
Copy-Item (Join-Path $diagSrc "*.c"), (Join-Path $diagSrc "*.h"), (Join-Path $diagSrc "*.inf") $diagDst -Force

$usbInfs = @(
    "MdeModulePkg/Bus/Pci/UhciDxe/UhciDxe.inf",
    "MdeModulePkg/Bus/Pci/EhciDxe/EhciDxe.inf",
    "MdeModulePkg/Bus/Usb/UsbBusDxe/UsbBusDxe.inf",
    "MdeModulePkg/Bus/Usb/UsbKbDxe/UsbKbDxe.inf",
    "MdeModulePkg/Bus/Usb/UsbMassStorageDxe/UsbMassStorageDxe.inf"
)

#
# Patch 0009 (the native on-request port) keeps these five drivers in the
# shipped platform behind [Depex] gSse42HvUsbNativePolicyProtocolGuid, which
# the boot menu installs only on [U].  The diagnostic needs them dispatched at
# boot, so strip that Depex in the scratch tree only.  The shipped firmware
# volume is untouched: this script writes into the copy passed as -EdkRoot.
#
$depexGuid = "gSse42HvUsbNativePolicyProtocolGuid"
foreach ($inf in $usbInfs) {
    $path = Join-Path $edk $inf
    $text = Get-Content $path -Raw
    if ($text -match [regex]::Escape($depexGuid)) {
        $text = [regex]::Replace($text, '(?ms)\r?\n#\r?\n# Gated:.*?\[Depex\]\r?\n\s*gSse42HvUsbNativePolicyProtocolGuid\s*$', "`r`n")
        Set-Content -Path $path -Value $text -Encoding ascii -NoNewline
        if ((Get-Content $path -Raw) -match [regex]::Escape($depexGuid)) {
            throw "could not strip the native-USB Depex from $inf"
        }
        Write-Log "Depex: stripped the native-USB gate from $inf (diagnostic tree only)"
    }
}

# --- the diagnostic loader envelope (scratch tree only) ---------------------
#
# GenPage's default is compiled into the frozen BaseTools binary, so passing
# -f/-b to the three PostBuild calls is what actually moves the table.  The
# three boot stubs are pre-assembled 4 KiB .com files: at offset 0x306 is the
# `mov eax, 0x93000` immediate (CR3, = page-table base) and at 0x344 the
# `mov ebx, 0x73000` immediate (length of the copy, = table file offset).
# Patch both, and assert the opcodes so a future series that moves the bytes
# fails here instead of producing an unbootable loader.
#
function Set-LoaderStub([string]$path, [uint32]$base, [uint32]$copyLength) {
    $bytes = [System.IO.File]::ReadAllBytes($path)
    if ($bytes.Length -lt 0x348) { throw "loader stub is too short: $path" }
    if (($bytes[0x305] -ne 0xB8) -or ($bytes[0x343] -ne 0xBB)) {
        throw ("loader stub layout changed (expected mov eax at 0x305 / " +
               "mov ebx at 0x343): $path")
    }
    $oldBase = [BitConverter]::ToUInt32($bytes, 0x306)
    $oldCopy = [BitConverter]::ToUInt32($bytes, 0x344)
    [Array]::Copy([BitConverter]::GetBytes([uint32]$base), 0, $bytes, 0x306, 4)
    [Array]::Copy([BitConverter]::GetBytes([uint32]$copyLength), 0, $bytes, 0x344, 4)
    [System.IO.File]::WriteAllBytes($path, $bytes)
    Write-Log (("loader: {0}: page table 0x{1:X5} (was 0x{2:X5}), copy " +
                "0x{3:X5} (was 0x{4:X5})") -f (Split-Path $path -Leaf), $base,
               $oldBase, $copyLength, $oldCopy)
}

foreach ($stub in @("St16_64.com", "St32_64.com", "Start64.com")) {
    Set-LoaderStub (Join-Path $edk "DuetPkg\BootSector\bin\$stub") $pageBase $pageOffset
}

#
# Keep the .S sources in step for provenance (they are not rebuilt here: the
# .com files above are what BootSector/bin ships).
#
foreach ($src in @("st16_64.S", "st32_64.S", "start64.S")) {
    $path = Join-Path $edk "DuetPkg\BootSector\$src"
    $text = Get-Content $path -Raw
    $text = $text.Replace(".long 0x93000", (".long 0x{0:X5}" -f $pageBase))
    $text = $text.Replace(".long 0x73000", (".long 0x{0:X5}" -f $pageOffset))
    Set-Content -Path $path -Value $text -Encoding ascii -NoNewline
}

$genPage = Join-Path $edk "BaseTools\Source\C\GenPage\GenPage.c"
$text = Get-Content $genPage -Raw
$text = [regex]::Replace($text,
    '#define EFI_PAGE_BASE_OFFSET_IN_LDR\s+0x[0-9A-Fa-f]+',
    ('#define EFI_PAGE_BASE_OFFSET_IN_LDR 0x{0:X5}' -f $pageOffset))
Set-Content -Path $genPage -Value $text -Encoding ascii -NoNewline

#
# PostBuild.bat calls the frozen GenPage.exe three times without options; add
# the -f/-b pair to each call.  Strip an earlier pair first so -NoBuild reruns
# are idempotent.
#
$postBuild = Join-Path $edk "DuetPkg\PostBuild.bat"
$lines = [System.IO.File]::ReadAllText($postBuild) -split "`r?`n"
$patched = 0
for ($i = 0; $i -lt $lines.Count; $i++) {
    if ($lines[$i] -notmatch 'GenPage\.exe') { continue }
    $line = $lines[$i] -replace '\s-f\s+0x[0-9A-Fa-f]+\s+-b\s+0x[0-9A-Fa-f]+', ''
    if ($line -match '^(.*GenPage\.exe)\s+(\S+)\s+-o\s+(\S+)\s*$') {
        $lines[$i] = ("{0} {1} -f 0x{2:X5} -b 0x{3:X5} -o {4}" -f `
            $matches[1], $matches[2], $pageOffset, $pageBase, $matches[3])
        $patched++
    }
}
if ($patched -ne 3) {
    throw "expected three GenPage calls in $postBuild, patched $patched"
}
[System.IO.File]::WriteAllText($postBuild, ($lines -join "`r`n"))
Write-Log "PostBuild: GenPage now receives -f 0x$($pageOffset.ToString('X5')) -b 0x$($pageBase.ToString('X5')) on all three calls"
$usbBlock = @"
  #
  # DIAGNOSTIC VARIANT ONLY - native USB, added by hw/duet/build_usb_diag.ps1.
  # The shipped DuetPkg.fdf/DuetPkgX64.dsc do not contain these lines.
  #
  # UHCI + EHCI are the host controllers edk2-stable201808 provides (there is
  # no OhciDxe and no XhciDxe binding in this tree's DuetPkg configuration);
  # UsbBus enumerates, UsbMassStorage publishes the BlockIo, UsbKb keeps the
  # keyboard alive once the EHCI legacy-support bit is cleared.
  #
"@
# --- FDF variant: USB + the diagnostic, INT13 untouched ---------------------
$fdfSrc = Join-Path $edk "DuetPkg\DuetPkg.fdf"
$fdfDst = Join-Path $edk "DuetPkg\DuetPkgUsbDiag.fdf"
$fdf = Get-Content $fdfSrc -Raw
#
# The shipped platform already lists the five drivers (patch 0009), so only
# add the ones that are missing.  Master's diagnostic was written against a
# platform without them; the merged tree has them, and a duplicate INF line
# would put the same FFS file in the volume twice.
#
$missing = @($usbInfs | Where-Object { $fdf -notmatch [regex]::Escape("INF  $_") })
if ($missing.Count -gt 0) {
    foreach ($inf in $missing) { $usbBlock += "`r`nINF  $inf" }
    $usbBlock += "`r`n"
} else {
    $usbBlock = ""
}
$anchor = "INF  FatPkg/EnhancedFatDxe/Fat.inf"
if ($fdf -notmatch [regex]::Escape($anchor)) { throw "FDF anchor not found: $anchor" }
$insert = "INF  DuetPkg/UsbDiagDxe/UsbDiagDxe.inf`r`n`r`n" + $usbBlock
if ($NoInt13) {
    #
    # A/B needs exactly one block producer: with Int13BlockIoDxe gone, the
    # only way any volume can appear is the native USB stack - whatever the
    # BIOS itself can see through INT 13h.
    #
    $fdf = $fdf.Replace(
        "INF  DuetPkg/Int13BlockIoDxe/Int13BlockIoDxe.inf",
        "#INF  DuetPkg/Int13BlockIoDxe/Int13BlockIoDxe.inf   (removed by -NoInt13)")
}
$fdf = $fdf.Replace($anchor, $insert + $anchor)
Set-Content -Path $fdfDst -Value $fdf -Encoding ascii -NoNewline

# --- DSC variant: components; the legacy-support PCD comes from the base ----
$dscSrc = Join-Path $edk "DuetPkg\DuetPkgX64.dsc"
$dscDst = Join-Path $edk "DuetPkg\DuetPkgX64UsbDiag.dsc"
$dsc = Get-Content $dscSrc -Raw
$dsc = $dsc.Replace("FLASH_DEFINITION               = DuetPkg/DuetPkg.fdf",
                    "FLASH_DEFINITION               = DuetPkg/DuetPkgUsbDiag.fdf")
if ($dsc -notmatch "DuetPkgUsbDiag.fdf") { throw "DSC FLASH_DEFINITION replace failed" }

#
# The legacy-USB handoff PCD is platform configuration, not a switch of this
# script.  Patch 0009 restores it in DuetPkgX64.dsc with a DO-NOT-DELETE
# comment: deleting it compiles EhcClearLegacySupport() out of EhciDxe and
# UhciTurnOffUsbEmulation() out of UhciDxe (MdeModulePkg.dec defaults the
# FeaturePcd to FALSE), and a diagnostic volume built that way would silently
# measure a firmware that never takes the controller.  Refuse to build.
#
$pcdLine = "gEfiMdeModulePkgTokenSpaceGuid.PcdTurnOffUsbLegacySupport|TRUE"
if ($dsc -notmatch [regex]::Escape($pcdLine)) {
    throw ("the platform DSC has no '$pcdLine'.  Patch 0009 restores the " +
           "legacy-USB handoff; restore the [PcdsFeatureFlag] section in " +
           "DuetPkg/DuetPkgX64.dsc instead of deleting it as dead configuration.")
}
if ($LegacyPcdOff) {
    #
    # A/B fixture only: rebuild the exact pre-0009 behaviour by deleting the
    # section from the generated variant.  Never use it for an operator image.
    #
    $start = $dsc.IndexOf("[PcdsFeatureFlag]")
    $next  = $dsc.IndexOf("`n[", $start + 1)
    if (($start -lt 0) -or ($next -lt 0)) { throw "cannot locate the [PcdsFeatureFlag] section" }
    $dsc = $dsc.Remove($start, $next + 1 - $start)
    Write-Log "PCD: removed [PcdsFeatureFlag] from the variant (-LegacyPcdOff, A/B only)"
}

$compAnchor = "  DuetPkg/NvTest/NvTest.inf"
if ($dsc -notmatch [regex]::Escape($compAnchor)) { throw "DSC component anchor not found" }
$compLines = @(
    "  #",
    "  # DIAGNOSTIC VARIANT ONLY - native USB + the enumeration diagnostic.",
    "  #",
    "  MdeModulePkg/Bus/Pci/UhciDxe/UhciDxe.inf",
    "  MdeModulePkg/Bus/Pci/EhciDxe/EhciDxe.inf",
    "  MdeModulePkg/Bus/Usb/UsbBusDxe/UsbBusDxe.inf",
    "  MdeModulePkg/Bus/Usb/UsbKbDxe/UsbKbDxe.inf",
    "  MdeModulePkg/Bus/Usb/UsbMassStorageDxe/UsbMassStorageDxe.inf"
)
$diagFlags = @()
if ($SeedBootOrder) { $diagFlags += "/DUSB_DIAG_SEED_BOOTORDER=1" }
if ($ClearLegacy) { $diagFlags += "/DUSB_DIAG_CLEAR_LEGACY=1" }
if ($diagFlags.Count -gt 0) {
    $compLines += @(
        "  DuetPkg/UsbDiagDxe/UsbDiagDxe.inf {",
        "    <BuildOptions>",
        ("      MSFT:*_*_*_CC_FLAGS = " + ($diagFlags -join " ")),
        "  }"
    )
} else {
    $compLines += "  DuetPkg/UsbDiagDxe/UsbDiagDxe.inf"
}
# Only add the component lines the merged platform does not already carry.
$compLines = @($compLines | Where-Object { $dsc -notmatch [regex]::Escape($_.Trim()) })
$compBlock = ($compLines -join "`r`n") + "`r`n"
$dsc = $dsc.Replace($compAnchor, $compBlock + $compAnchor)
Set-Content -Path $dscDst -Value $dsc -Encoding ascii -NoNewline

# --- the pre-0006 BDS, for the A/B reproduction only -----------------------
$bds = Join-Path $edk "IntelFrameworkModulePkg\Universal\BdsDxe\BdsEntry.c"
$bdsBackup = Join-Path $out "BdsEntry.c.fixed"
if ($PreFixedBds) {
    if (-not (Test-Path $bdsBackup)) { Copy-Item $bds $bdsBackup -Force }
    $text = Get-Content $bds -Raw
    $from = "  BdsLibConnectAll ();`r`n  BdsLibEnumerateAllBootOption (&BootLists);"
    $to = "  BdsLibEnumerateAllBootOption (&BootLists);"
    if ($text.Contains($from)) {
        Set-Content -Path $bds -Value $text.Replace($from, $to) -Encoding ascii -NoNewline
        Write-Log "BDS: reverted the unconditional BdsLibConnectAll() (pre-0006 behaviour)"
    } else {
        Write-Log "BDS: WARNING - the ConnectAll anchor was not found; the tree may already be reverted"
    }
} elseif (Test-Path $bdsBackup) {
    Copy-Item $bdsBackup $bds -Force
    Write-Log "BDS: restored the patched (0006) BdsEntry.c"
}

# --- environment -----------------------------------------------------------
$nasm = if ($NasmDir) { (Resolve-Path $NasmDir).Path } else { "" }
if ($nasm -eq "") { throw "-NasmDir is required: the 201808 build_rule assembles with nasm.exe" }
$env:WORKSPACE = $edk
$env:EDK_TOOLS_PATH = Join-Path $edk "BaseTools"
$env:EDK_TOOLS_BIN = $bt
$env:BASE_TOOLS_PATH = $env:EDK_TOOLS_PATH
$env:PYTHONPATH = Join-Path $edk "BaseTools\Source\Python"
$env:PATH = "$nasm;$bt;$($py | Split-Path);$env:PATH"
$env:CL = ""
$env:_CL_ = ""
$env:TMP = $tmp
$env:TEMP = $tmp

$vcvars = Join-Path $VsInstall "VC\Auxiliary\Build\vcvarsall.bat"
if (-not (Test-Path $vcvars)) { throw "vcvarsall.bat not found under $VsInstall" }

$buildDir = Join-Path $edk "Build\DuetPkgX64\RELEASE_VS2015x86"
$fv = Join-Path $buildDir "FV\DUETEFIMAINFV.Fv"
$efildr = Join-Path $buildDir "FV\Efildr20"
$started = Get-Date

if (-not $NoBuild) {
    #
    # The frozen BaseTools\Bin\Win32\GenFds.exe (and the bt32 copy) cannot
    # import its own package under a modern Python, so build.py's own GenFds
    # step always fails here - exactly as hw/duet/build_fv_ci.ps1 documents.
    # build.py is therefore used for what it does correctly (AutoGen, compile,
    # link, the .efi files); the volume is assembled below by GenFds run from
    # the era-correct Python 2.7, then PostBuild produces Efildr20.
    #
    # Delete the diagnostic modules' .efi files first, so a compile error in
    # them cannot be hidden by a stale binary from an earlier run.
    #
    Get-ChildItem -Path (Join-Path $buildDir "X64") -Recurse -Filter "UsbDiagDxe.efi" -ErrorAction SilentlyContinue |
        Remove-Item -Force
    foreach ($m in @("UhciDxe", "EhciDxe", "UsbBusDxe", "UsbKbDxe", "UsbMassStorageDxe")) {
        Get-ChildItem -Path (Join-Path $buildDir "X64") -Recurse -Filter "$m.efi" -ErrorAction SilentlyContinue |
            Remove-Item -Force
    }
    Remove-Item $fv, $efildr -Force -ErrorAction SilentlyContinue

    $buildLog = Join-Path $out "build-compile.log"
    $rc = Invoke-Cmd "build" @"
call "$vcvars" x86_amd64
if errorlevel 1 exit /b 91
set WORKSPACE=$edk
set EDK_TOOLS_PATH=$($env:EDK_TOOLS_PATH)
set EDK_TOOLS_BIN=$bt
set BASE_TOOLS_PATH=$($env:BASE_TOOLS_PATH)
set PYTHONPATH=$($env:PYTHONPATH)
set PATH=$nasm;$bt;$($py | Split-Path);%PATH%
set TMP=$tmp
set TEMP=$tmp
cd /d "$edk"
"$py" BaseTools\Source\Python\build\build.py -p DuetPkg\DuetPkgX64UsbDiag.dsc -a X64 -t VS2015x86 -b RELEASE -n 8 > "$buildLog" 2>&1
exit /b 0
"@
    $compileErrors = Select-String -Path $buildLog -Pattern 'error C[0-9]{4}|fatal error|error F002' -ErrorAction SilentlyContinue
    if ($compileErrors) {
        $compileErrors | Select-Object -First 10 | ForEach-Object { Write-Log $_.Line.Trim() }
        throw "compile failed (see $buildLog)"
    }
    $builtDiag = Get-ChildItem -Path (Join-Path $buildDir "X64") -Recurse -Filter "UsbDiagDxe.efi" -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $builtDiag) { throw "UsbDiagDxe.efi was not produced (see $buildLog)" }
    Write-Log ("compile OK: {0} {1} bytes" -f $builtDiag.FullName, $builtDiag.Length)
}

#
# PostBuild LZMA-compresses this file, and when it is missing the old script
# still ran GenPage over a truncated Efildr20Pure and reported a tiny "pure"
# size (the 2026-12-10 17-block attempt produced 36,970 B this way and then
# panicked in Bochs).  Fail here instead.
#
$dxeCore = Join-Path $buildDir "X64\DxeCore.efi"
if (-not (Test-Path $dxeCore)) {
    throw ("DxeCore.efi was not produced ($dxeCore); PostBuild cannot build " +
           "Efildr20 - see $buildLog")
}

# --- assemble the volume with the era-correct Python 2.7 -------------------
$rc = Invoke-Cmd "genfds" @"
call "$vcvars" x86_amd64
if errorlevel 1 exit /b 91
set WORKSPACE=$edk
set EDK_TOOLS_PATH=$($env:EDK_TOOLS_PATH)
set EDK_TOOLS_BIN=$bt
set BASE_TOOLS_PATH=$($env:BASE_TOOLS_PATH)
set PYTHONPATH=$($env:PYTHONPATH)
set PATH=$nasm;$bt;$($py | Split-Path);%PATH%
set TMP=$tmp
set TEMP=$tmp
cd /d "$edk"
"$py" -m GenFds.GenFds -f "$edk\DuetPkg\DuetPkgUsbDiag.fdf" --conf="$edk\Conf" -o "$buildDir" -t VS2015x86 -b RELEASE -p "$edk\DuetPkg\DuetPkgX64UsbDiag.dsc" -a X64
if errorlevel 1 exit /b 96
"@
    if ($rc -ne 0) { throw "GenFds failed with exit code $rc (log: $log)" }

if (-not (Test-Path $fv)) { throw "GenFds produced no $fv" }
if ((Get-Item $fv).LastWriteTime -lt $started) { throw "$fv was not regenerated by this run" }

# --- Efildr20 (the loader the boot sector starts) -------------------------
$rc = Invoke-Cmd "postbuild" @"
call "$vcvars" x86_amd64
if errorlevel 1 exit /b 91
set WORKSPACE=$edk
set EDK_TOOLS_BIN=$bt
set PATH=$nasm;$bt;%PATH%
cd /d "$edk"
call DuetPkg\PostBuild.bat -p DuetPkg\DuetPkgX64UsbDiag.dsc -a X64 -b RELEASE -t VS2015x86
if errorlevel 1 exit /b 95
"@
if ($rc -ne 0) { throw "PostBuild failed with exit code $rc (log: $log)" }
if (-not (Test-Path $efildr)) { throw "PostBuild produced no $efildr" }

#
# Prove the envelope arithmetic before reporting a bootable image: the
# compressed loader must end before the page table, and GenPage must have
# produced exactly through the end of the table.
#
$pure = Join-Path $buildDir "FV\Efildr20Pure"
if (-not (Test-Path $pure)) { throw "PostBuild produced no $pure" }
$pureBytes = (Get-Item $pure).Length
if ($pureBytes -gt $pageOffset) {
    throw (("Efildr20Pure is 0x{0:X} ({1} B), past the page-table offset " +
            "0x{2:X}; rebuild with a larger -PageTableOffset (needs at least " +
            "0x{0:X})") -f $pureBytes, $pureBytes, $pageOffset)
}
$expectedEfildr = [int64]$pageOffset + 0x6000
$efiBytes = (Get-Item $efildr).Length
if ($efiBytes -ne $expectedEfildr) {
    throw (("Efildr20 is {0} B, expected {1} B (page-table offset 0x{2:X} + " +
            "0x6000 table)") -f $efiBytes, $expectedEfildr, $pageOffset)
}
Write-Log (("loader envelope check: Efildr20Pure 0x{0:X} ({1} B) fits under " +
            "the 0x{2:X} page-table offset; Efildr20 0x{3:X} ({4} B)") -f `
           $pureBytes, $pureBytes, $pageOffset, $efiBytes, $efiBytes)

# --- report ----------------------------------------------------------------
Copy-Item $fv (Join-Path $out "DUETEFIMAINFV.Fv") -Force
Copy-Item $efildr (Join-Path $out "Efildr20") -Force
if (Test-Path (Join-Path $buildDir "FV\Efildr20Pure")) {
    Copy-Item (Join-Path $buildDir "FV\Efildr20Pure") (Join-Path $out "Efildr20Pure") -Force
}

$fvLen = (Get-Item $fv).Length
$fvHash = (Get-FileHash $fv -Algorithm SHA256).Hash
$efiLen = (Get-Item $efildr).Length
$efiHash = (Get-FileHash $efildr -Algorithm SHA256).Hash
$pure = Join-Path $buildDir "FV\Efildr20Pure"
$pureLen = if (Test-Path $pure) { (Get-Item $pure).Length } else { 0 }
$free = 0
$txt = Join-Path $buildDir "FV\DUETEFIMAINFV.Fv.txt"
if (Test-Path $txt) {
    $totalMatch = [regex]::Match((Get-Content $txt -Raw), 'EFI_FV_TOTAL_SIZE\s*=\s*(0x[0-9a-fA-F]+)')
    $takenMatch = [regex]::Match((Get-Content $txt -Raw), 'EFI_FV_TAKEN_SIZE\s*=\s*(0x[0-9a-fA-F]+)')
    if ($totalMatch.Success -and $takenMatch.Success) {
        $free = [Convert]::ToInt64($totalMatch.Groups[1].Value, 16) - [Convert]::ToInt64($takenMatch.Groups[1].Value, 16)
    }
}

$summary = [ordered]@{
    tool = "build_usb_diag.ps1"
    when = (Get-Date).ToString("o")
    edk_root = $edk
    page_table_offset = ("0x{0:X5}" -f $pageOffset)
    page_table_base = ("0x{0:X5}" -f $pageBase)
    page_table_end = ("0x{0:X5}" -f $pageTableEnd)
    seed_boot_order = [bool]$SeedBootOrder
    pre_fixed_bds = [bool]$PreFixedBds
    fv_bytes = $fvLen
    fv_sha256 = $fvHash
    fv_free_bytes = $free
    efildr20_bytes = $efiLen
    efildr20_sha256 = $efiHash
    efildr20_pure_bytes = $pureLen
}
$summary | ConvertTo-Json | Set-Content (Join-Path $out "RESULT.json") -Encoding ascii
@(
    "$fvHash  DUETEFIMAINFV.Fv",
    "$efiHash  Efildr20"
) | Set-Content (Join-Path $out "SHA256SUMS") -Encoding ascii

Write-Log ("FV        {0} {1} bytes free={2}" -f $fvHash, $fvLen, $free)
Write-Log ("Efildr20  {0} {1} bytes (Pure {2})" -f $efiHash, $efiLen, $pureLen)
Write-Log "OUT $out"
