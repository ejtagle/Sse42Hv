# Assert that the identity/support strings are present in a built UEFI PE.
#
# Why: a release could silently lose the banner (a refactor, a `#if`, a linker
# section change) and every other gate would still be green.  This check is
# deliberately a byte-presence check, not a rendering check: rendering is the
# boot-menu probe's job; this step answers "did the strings make it into the
# image that will be published?".
#
# The driver's banner lines are CHAR16 (gST->ConOut) and its DEBUG mirror is
# CHAR8, so both encodings are scanned.  The boot manager's splash/panel strings
# are CHAR8.
#
#   pwsh -File .github/scripts/assert-banner.ps1 `
#       -Pe out/ci-efi/Sse42HvDxe_prod.efi `
#       -Pe out/bootusb/Sse42HvBootMenu.efi
#
# SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
# SPDX-License-Identifier: BSD-2-Clause-Patent

param(
    [Parameter(Mandatory = $true)][string[]]$Pe,
    #
    # The support URL is the one string the user asked to be copyable from a
    # photo; the copyright holder is the AUTHORS/LICENSE holder (ASCII form in
    # the banner); the project name is the identity itself.
    #
    # "Version 0.59 build " is the release identity on the board: the driver
    # banner, the 80x25 menu row 0 and the [S] support page all compose it from
    # Sse42HvVersion.h.  Before 2026-12-13 only the graphics page and the
    # driver's COM2 banner carried it, so a text-only boot with no serial
    # capture could not tell which image was running.  Asserting the literal
    # here makes a regression a red build, not a bench-time surprise.
    #
    [string[]]$Require = @("Sse42HvDxe", "ko-fi.com/ejtagle", "Eduardo Jose Tagle", "Version 0.59 build ")
)

$ErrorActionPreference = "Stop"
$failed = $false

foreach ($path in $Pe) {
    if (-not (Test-Path $path)) {
        Write-Output "BANNER CHECK: FAILED - missing PE: $path"
        $failed = $true
        continue
    }

    $bytes = [System.IO.File]::ReadAllBytes((Resolve-Path $path).Path)

    # Decode the whole image as Latin-1 so ASCII and UTF-16LE can both be
    # searched without a `strings` dependency (Windows runners have no strings).
    $latin1 = [System.Text.Encoding]::GetEncoding(28591).GetString($bytes)
    $utf16  = [System.Text.Encoding]::Unicode.GetString($bytes)

    $missing = @()
    foreach ($needle in $Require) {
        $inAscii = $latin1.IndexOf($needle, [System.StringComparison]::Ordinal) -ge 0
        $inWide  = $utf16.IndexOf($needle, [System.StringComparison]::Ordinal) -ge 0
        if (-not ($inAscii -or $inWide)) {
            $missing += $needle
        }
    }

    $sha = (Get-FileHash -Algorithm SHA256 (Resolve-Path $path).Path).Hash.ToLower()
    $size = (Get-Item $path).Length
    if ($missing.Count -gt 0) {
        Write-Output ("BANNER CHECK: FAILED - {0} ({1} B sha256={2}) is missing: {3}" -f `
            (Split-Path $path -Leaf), $size, $sha, ($missing -join ", "))
        $failed = $true
    } else {
        Write-Output ("BANNER CHECK: OK - {0} ({1} B sha256={2}) contains: {3}" -f `
            (Split-Path $path -Leaf), $size, $sha, ($Require -join ", "))
    }
}

if ($failed) {
    Write-Output "BANNER CHECK: FAILED"
    exit 1
}

Write-Output "BANNER CHECK: OK"
exit 0
