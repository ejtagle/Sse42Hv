# Reproducible build of Sse42HvDxe.efi (Windows, no MSYS required)
#
#   powershell -ExecutionPolicy Bypass -File tools\build_efi.ps1 [-Target DEBUG|RELEASE|both]
#
# Requirements already satisfied in this workspace:
#   * EDK2 tree                 -> edkenv\edk2
#   * nasm 3.02 (win64)         -> tools\nasm-3.02\nasm.exe
#   * LLVM/clang + lld-link     -> used through the CLANGPDB toolchain
#   * GNU make 3.82             -> Sysprogs/VisualGDB
#   * Visual Studio + SDK       -> only for BaseTools (GenFw), not for the driver
#
# The driver itself must be built with a GCC-family toolchain (CLANGPDB here);
# VS cannot compile its GNU inline asm / attributes.

param([string]$Target = "both")

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $PSCommandPath)
$edk  = Join-Path $root "edkenv\edk2"
$nasm = Join-Path $root "tools\nasm-3.02"
$make = "C:\Program Files (x86)\Sysprogs\VisualGDB"
$vcvars = "C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat"

foreach ($p in @($edk, $nasm, $make)) {
    if (-not (Test-Path $p)) { throw "missing prerequisite: $p" }
}

# 1) BaseTools (GenFw) - built with MSVC, needed only by the linker step
$genfw = Join-Path $edk "BaseTools\Bin\Win32\GenFw.exe"
if (-not (Test-Path $genfw)) {
    Write-Host "building BaseTools (GenFw) with MSVC ..."
    cmd /c "call `"$vcvars`" >nul 2>&1 && cd /d `"$edk`" && edksetup.bat Rebuild > basetools.log 2>&1"
    if (-not (Test-Path $genfw)) { throw "BaseTools build did not produce GenFw.exe (see edkenv\edk2\basetools.log)" }
}

# 2) environment
$env:WORKSPACE            = $edk
$env:EDK_TOOLS_PATH       = Join-Path $edk "BaseTools"
$env:BASE_TOOLS_PATH      = $env:EDK_TOOLS_PATH
$env:CONF_PATH            = Join-Path $edk "Conf"
$env:PYTHON_COMMAND       = "python"
$env:PYTHONPATH           = Join-Path $edk "BaseTools\Source\Python"
$env:PATH = "$nasm;" + (Join-Path $edk "BaseTools\Bin\Win32") + ";C:\Program Files\LLVM\bin;$make;" +
            (Join-Path $edk "BaseTools\BinWrappers\WindowsLike") + ";" + $env:PATH
# The build driver normally uses multiprocessing, which this sandbox blocks.
# The tests\patch_edk_*.py patches make it run single-process when this is set.
$env:EDK_NO_MP = "1"

# 3) build
$targets = if ($Target -eq "both") { @("DEBUG","RELEASE") } else { @($Target) }
$ok = @()
foreach ($t in $targets) {
    Write-Host "=== building $t ==="
    Push-Location $edk
    cmd /c "python -u BaseTools\Source\Python\build\build.py -p Sse42Hv\Sse42HvDxe\Sse42HvDxe.dsc -a X64 -t CLANGPDB -b $t -n 4 > build_$t.txt 2>&1"
    $rc = $LASTEXITCODE
    Pop-Location
    $efi = Join-Path $edk "Build\Sse42Hv\${t}_CLANGPDB\X64\Sse42HvDxe.efi"
    if ($rc -ne 0 -or -not (Test-Path $efi)) {
        Write-Host "FAILED ($t) - see edkenv\edk2\build_$t.txt"
        Get-Content (Join-Path $edk "build_$t.txt") -Tail 15
        continue
    }
    $outDir = Join-Path $root "out"
    New-Item -ItemType Directory -Force -Path $outDir | Out-Null
    Copy-Item $efi (Join-Path $outDir "Sse42HvDxe_$t.efi") -Force
    Write-Host ("  -> out\Sse42HvDxe_{0}.efi  {1:N0} bytes" -f $t, (Get-Item $efi).Length)
    $ok += $t
}

# 4) sanity check of the artifacts
foreach ($t in $ok) {
    $p = Join-Path $root "out\Sse42HvDxe_$t.efi"
    $hdr = & llvm-readobj --file-headers $p 2>&1 | Out-String
    $sub = if ($hdr -match 'IMAGE_SUBSYSTEM_EFI_BOOT_SERVICE_DRIVER') { "ok" } else { "UNEXPECTED" }
    $mach = if ($hdr -match 'IMAGE_FILE_MACHINE_AMD64') { "ok" } else { "UNEXPECTED" }
    Write-Host ("  {0}: machine={1} subsystem={2} sha256={3}" -f $t, $mach, $sub, (Get-FileHash $p -Algorithm SHA256).Hash.Substring(0,16))
}
