# Private build of Sse42HvDxe from the v29-audit linked worktree.
#
#   powershell -ExecutionPolicy Bypass -File tools\build_v29.ps1 [-Target RELEASE|DEBUG] [-Trace]
#
# Why a private package: several agents share edkenv\edk2.  The shared package
# edkenv\edk2\Sse42Hv\Sse42HvDxe and its Build\Sse42Hv subtree are NOT touched
# by this script - sources are copied into Sse42HvV29\Sse42HvDxe, whose DSC/INF
# carry renamed platform/output paths.  Two builds can therefore run without
# clobbering each other, and a rig owned by another agent keeps its binary.
#
# -Trace patches SSE42HV_TRACE_EXITS to 1 in the PRIVATE COPY only (used to
# compile-check the trace-gated code).

param(
    [string]$Target = "RELEASE",
    [switch]$Trace
)

$ErrorActionPreference = "Stop"
$root  = Split-Path -Parent (Split-Path -Parent $PSCommandPath)
$repo  = Join-Path $root "work\Sse42HvDxe-v29"
$edk   = Join-Path $root "edkenv\edk2"
$nasm  = Join-Path $root "tools\nasm-3.02"
$make  = "C:\Program Files (x86)\Sysprogs\VisualGDB"
$pkg   = Join-Path $edk "Sse42HvV29\Sse42HvDxe"

if (-not (Test-Path (Join-Path $repo "Emulator.c"))) { throw "missing worktree: $repo" }
if (-not (Test-Path $edk)) { throw "missing EDK2 tree: $edk" }

# 1) refresh the private package from the worktree
New-Item -ItemType Directory -Force -Path $pkg | Out-Null
foreach ($ext in @("*.c","*.h","*.S","*.asm","*.dec","*.inf")) {
    Get-ChildItem $repo -Filter $ext -File | Copy-Item -Destination $pkg -Force
}

# 2) INF: point [Packages] at the private DEC (same directory as the module)
$inf = Join-Path $pkg "Sse42HvDxe.inf"
(Get-Content $inf -Raw) -replace 'Sse42Hv/Sse42HvDxe/Sse42HvDxe\.dec',
                                 'Sse42HvV29/Sse42HvDxe/Sse42HvDxe.dec' |
    Set-Content $inf -Encoding ascii

# 3) DSC: private platform name / GUID / output dir / component path
$dsc = Join-Path $pkg "Sse42HvDxeV29.dsc"
$text = Get-Content (Join-Path $repo "Sse42HvDxe.dsc") -Raw
$text = $text -replace 'PLATFORM_NAME\s+= Sse42Hv',    'PLATFORM_NAME                  = Sse42HvV29'
$text = $text -replace 'PLATFORM_GUID\s+= [0-9A-Fa-f-]+',
                        'PLATFORM_GUID                  = 5B1C9D42-7A6E-4F03-B8D2-9E4A1C6F7B20'
$text = $text -replace 'OUTPUT_DIRECTORY\s+= Build/Sse42Hv',
                        'OUTPUT_DIRECTORY               = Build/Sse42HvV29'
$text = $text -replace 'Sse42Hv/Sse42HvDxe/Sse42HvDxe\.inf',
                        'Sse42HvV29/Sse42HvDxe/Sse42HvDxe.inf'
$text | Set-Content $dsc -Encoding ascii

# 4) optional trace build: patch the PRIVATE copy of Internal.h only
$internal = Join-Path $pkg "Internal.h"
if ($Trace) {
    $t = Get-Content $internal -Raw
    $t2 = $t -replace '#define\s+SSE42HV_TRACE_EXITS\s+0', '#define SSE42HV_TRACE_EXITS 1'
    if ($t2 -eq $t) { throw "could not enable SSE42HV_TRACE_EXITS in the private Internal.h" }
    $t2 | Set-Content $internal -Encoding ascii
    Write-Host "trace: SSE42HV_TRACE_EXITS=1 in the private package"
}

# 5) environment (same as tools\build_efi.ps1)
$env:WORKSPACE      = $edk
$env:EDK_TOOLS_PATH = Join-Path $edk "BaseTools"
$env:BASE_TOOLS_PATH = $env:EDK_TOOLS_PATH
$env:CONF_PATH      = Join-Path $edk "Conf"
$env:PYTHON_COMMAND = "python"
$env:PYTHONPATH     = Join-Path $edk "BaseTools\Source\Python"
$env:PATH = "$nasm;" + (Join-Path $edk "BaseTools\Bin\Win32") + ";C:\Program Files\LLVM\bin;$make;" +
            (Join-Path $edk "BaseTools\BinWrappers\WindowsLike") + ";" + $env:PATH
$env:EDK_NO_MP = "1"

# 6) build
Write-Host "=== building $Target (private package Sse42HvV29) ==="
$sw = [Diagnostics.Stopwatch]::StartNew()
Push-Location $edk
cmd /c "python -u BaseTools\Source\Python\build\build.py -p Sse42HvV29\Sse42HvDxe\Sse42HvDxeV29.dsc -a X64 -t CLANGPDB -b $Target -n 4 > build_v29_$Target.txt 2>&1"
$rc = $LASTEXITCODE
Pop-Location
$sw.Stop()
$efi = Join-Path $edk "Build\Sse42HvV29\${Target}_CLANGPDB\X64\Sse42HvDxe.efi"
Write-Host ("build rc=$rc wall={0:N1}s" -f $sw.Elapsed.TotalSeconds)
if ($rc -ne 0 -or -not (Test-Path $efi)) {
    Write-Host "FAILED - tail of log:"
    Get-Content (Join-Path $edk "build_v29_$Target.txt") -Tail 40
    exit 1
}
$outDir = Join-Path $root "out"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null
$dest = Join-Path $outDir ("Sse42HvDxe_v29_{0}{1}.efi" -f $Target, $(if ($Trace) { "_trace" } else { "" }))
Copy-Item $efi $dest -Force
Write-Host ("  -> {0}  {1:N0} bytes  sha256={2}" -f $dest, (Get-Item $dest).Length,
            (Get-FileHash $dest -Algorithm SHA256).Hash)
exit 0
