# CI helper: enforce docs/ISA_BASELINE.md on the PE images a job just built.
#
#   pwsh -File .github/scripts/assert-isa.ps1 `
#       -Pe out/ci-efi/Sse42HvDxe_prod.efi,out/ci-efi/Sse42HvDxe_diag.efi `
#       -MapRoot edk2/Build -GuestProbes
#
# Every image is disassembled and checked for instructions the target CPU
# cannot execute (BMI1/BMI2, SSE4.2, POPCNT, MOVBE, AES/PCLMUL, XSAVE, AVX/VEX,
# FMA/F16C, SHA, RDRAND/RDSEED, RDTSCP, INVPCID, ...).  `-GuestProbes` allows
# the reviewed guest-mode probe encodings (hw/platform/DxeMain.c GuestModeSelfTest and
# VmxExitAsm.S VmxAsmPcmpistriStorm*); it must be passed only for the driver,
# whose probes run in VMX non-root after VMLAUNCH.
#
# The linker map is used for function attribution only; without one the guard
# still fails on a violation but names the function `<unknown>`.
#
# SPDX-FileCopyrightText: 2026 Eduardo Jose Tagle <ejtagle@hotmail.com>
# SPDX-License-Identifier: BSD-2-Clause-Patent

param(
    [Parameter(Mandatory = $true)][string[]]$Pe,
    [string[]]$MapRoot = @(),
    [switch]$GuestProbes,
    [string]$Objdump = ""
)

$ErrorActionPreference = "Stop"

$repo = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
$guard = Join-Path $repo "tools\isa_guard.py"
if (-not (Test-Path $guard)) { throw "assert-isa: missing $guard" }

$images = @($Pe | Where-Object { $_ } | ForEach-Object {
    if (-not (Test-Path $_)) { throw "assert-isa: missing PE image: $_" }
    (Resolve-Path $_).Path
})
if ($images.Count -eq 0) { throw "assert-isa: no PE images given" }

# One enumeration, name -> path.  build-profiles.ps1 / build-bootmenu.ps1 copy
# each image's map next to it, so normally no recursion is needed at all.
$maps = @{}
foreach ($root in @($MapRoot | Where-Object { $_ })) {
    if (-not (Test-Path $root)) { throw "assert-isa: missing map root: $root" }
    Get-ChildItem -Path $root -Recurse -File -Filter "*.map" -ErrorAction SilentlyContinue |
        ForEach-Object {
            if (-not $maps.ContainsKey($_.Name)) { $maps[$_.Name] = $_.FullName }
        }
}

$failed = @()
foreach ($image in $images) {
    $mapName = [System.IO.Path]::GetFileNameWithoutExtension($image) + ".map"
    $map = if ($maps.ContainsKey($mapName)) { $maps[$mapName] } else { "" }

    $guardArgs = @("-u", $guard)
    if ($map) { $guardArgs += @("--map", $map) }
    if ($GuestProbes) { $guardArgs += "--guest-probes" }
    if ($Objdump) { $guardArgs += @("--objdump", $Objdump) }
    $guardArgs += $image

    & python @guardArgs
    if ($LASTEXITCODE -ne 0) { $failed += (Split-Path -Leaf $image) }
}

if ($failed.Count -gt 0) {
    throw ("ISA BASELINE GUARD FAILED: {0} - see docs/ISA_BASELINE.md" -f ($failed -join ", "))
}
Write-Output ("ISA BASELINE GUARD: OK ({0} image(s) checked)" -f $images.Count)
exit 0
