# Build OVMF with Sse42HvDxe embedded and serial debug output.
#
#   powershell -ExecutionPolicy Bypass -File tools\build_ovmf.ps1
#
# Requires CryptoPkg/Library/OpensslLib/openssl to be populated (EDK2 submodule,
# OpenSSL 3.5.x for this tree - OpensslLib.inf references crypto/sm3/legacy_sm3.c).

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $PSCommandPath)
$edk  = Join-Path $root "edkenv\edk2"
$nasm = Join-Path $root "tools\nasm-3.02"
$make = "C:\Program Files (x86)\Sysprogs\VisualGDB"

$openssl = Join-Path $edk "CryptoPkg\Library\OpensslLib\openssl"
if (-not (Test-Path (Join-Path $openssl "crypto"))) {
    throw "OpenSSL sources missing: expected them under $openssl (crypto/, include/, providers/, ssl/)"
}

$env:WORKSPACE       = $edk
$env:EDK_TOOLS_PATH  = Join-Path $edk "BaseTools"
$env:BASE_TOOLS_PATH = $env:EDK_TOOLS_PATH
$env:CONF_PATH       = Join-Path $edk "Conf"
$env:PYTHON_COMMAND  = "python"
$env:PYTHONPATH      = Join-Path $edk "BaseTools\Source\Python"
$env:PATH = "$nasm;" + (Join-Path $edk "BaseTools\Bin\Win32") + ";C:\Program Files\LLVM\bin;$make;" +
            (Join-Path $edk "BaseTools\BinWrappers\WindowsLike") + ";" + $env:PATH
$env:EDK_NO_MP = "1"

$log = Join-Path $edk "build_ovmf.txt"
$buildCmd = "python -u BaseTools\Source\Python\build\build.py -p OvmfPkg\OvmfPkgX64.dsc -a X64 -t CLANGPDB -b DEBUG " +
      "-D DEBUG_ON_SERIAL_PORT=TRUE -D NETWORK_TLS_ENABLE=FALSE -D SECURE_BOOT_ENABLE=FALSE " +
      "-D TPM_ENABLE=FALSE -D SMM_REQUIRE=FALSE -n 4 > build_ovmf.txt 2>&1"
Push-Location $edk
cmd /c $buildCmd
$rc = $LASTEXITCODE
Pop-Location

if ($rc -ne 0) {
    Write-Host "build failed (rc=$rc); last errors:"
    Get-Content $log | Where-Object { $_ -match ': error|error [0-9]{4}' } | Select-Object -First 10 |
        ForEach-Object { "  " + $_ }
    exit $rc
}

$fv = Join-Path $edk "Build\OvmfX64\DEBUG_CLANGPDB\FV"
Get-ChildItem $fv -Filter "*.fd" | ForEach-Object { "  produced: {0}  {1:N0} bytes" -f $_.Name, $_.Length }
$outDir = Join-Path $root "out"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null
Copy-Item (Join-Path $fv "*.fd") $outDir -Force
Write-Host "copied firmware images to $outDir"
