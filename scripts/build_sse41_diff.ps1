# Build the SSE4.1 differential harness.
#
#   powershell -ExecutionPolicy Bypass -File scripts\build_sse41_diff.ps1
#
# The oracle is Bochs's own SoftFloat (cpu/softfloat3e) linked in unchanged, so
# this compiles those sources first and caches the objects.  The harness itself
# (#include "../hw/emu/EmulatorSse41.h") is the driver's shipped model.
param(
    [string]$Bochs = "",
    [string]$Out = "",
    [switch]$Rebuild
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $PSCommandPath)
if ($Bochs -eq "") { $Bochs = Join-Path $root "..\..\edkenv\Bochs\bochs" }
if ($Out -eq "")   { $Out   = Join-Path $root "..\..\tmp\sse41_diff" }
$Bochs = (Resolve-Path $Bochs).Path
$sf = Join-Path $Bochs "cpu\softfloat3e"
if (-not (Test-Path $sf)) { throw "missing Bochs softfloat sources: $sf" }

$clang = (Get-Command clang++).Source
New-Item -ItemType Directory -Force -Path $Out | Out-Null
$objDir = Join-Path $Out "softfloat"
New-Item -ItemType Directory -Force -Path $objDir | Out-Null

$incs = @("-I", (Join-Path $sf "include"), "-I", $sf, "-I", $Bochs)
$objs = @()
$srcs = Get-ChildItem $sf -Recurse -Filter "*.cc" | Sort-Object FullName
$compiled = 0
foreach ($s in $srcs) {
    $sub  = if ($s.FullName -match '8086-SSE') { 'sse_' } else { '' }
    $obj  = Join-Path $objDir ($sub + $s.BaseName + ".o")
    if ($Rebuild -or -not (Test-Path $obj) -or (Get-Item $obj).LastWriteTime -lt $s.LastWriteTime) {
        & $clang -std=c++17 -O2 -w @incs -c $s.FullName -o $obj
        if ($LASTEXITCODE -ne 0) {
            # The division primitives need x86 asm helpers this build omits;
            # nothing in the SSE4.1 set divides, so they are not needed.
            if ($s.BaseName -match '_div$|_rem$') { continue }
            throw "softfloat compile failed: $($s.Name)"
        }
        $compiled++
    }
    if (Test-Path $obj) { $objs += $obj }
}
Write-Host ("softfloat: {0} objects ({1} recompiled)" -f $objs.Count, $compiled)

$exe = Join-Path $Out "sse41_diff.exe"
$hincs = @("-I", (Join-Path $sf "include"), "-I", $sf, "-I", $Bochs)
#
# -msse4.1: --hw-rows replays the KAT rows through the host's real SSE4.1
# instructions (the silicon tie-breaker for the DPPS/DPPD rounding question).
# The rest of the harness is scalar and unaffected.
#
& $clang -std=c++17 -O2 -fno-strict-aliasing '-msse4.1' @hincs (Join-Path $root "scripts\sse41_diff.cc") @objs -o $exe
if ($LASTEXITCODE -ne 0) { throw "harness link failed" }
Write-Host ("built {0} ({1:N0} bytes)" -f $exe, (Get-Item $exe).Length)
