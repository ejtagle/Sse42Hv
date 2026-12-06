# Fast syntax/type check of the v29-audit sources using the flags and AutoGen.h
# of the last shared RELEASE build (no link, no object output).  This is NOT a
# substitute for the EDK2 build - it exists so an edit can be checked in seconds
# without perturbing a running Bochs rig for minutes.
param([string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe-v29")
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$edk  = Join-Path $root "edkenv\edk2"
$ag   = Join-Path $edk "Build\Sse42Hv\RELEASE_CLANGPDB\X64\Sse42Hv\Sse42HvDxe\Sse42HvDxe\DEBUG"
$inc = @(
  $Repo, $ag,
  (Join-Path $edk "MdePkg"), (Join-Path $edk "MdePkg\Include"),
  (Join-Path $edk "MdePkg\Test\UnitTest\Include"), (Join-Path $edk "MdePkg\Test\Mock\Include"),
  (Join-Path $edk "MdePkg\Library\MipiSysTLib\mipisyst\library\include"),
  (Join-Path $edk "MdePkg\Include\X64"),
  (Join-Path $edk "MdeModulePkg"), (Join-Path $edk "MdeModulePkg\Test\Mock\Include"),
  (Join-Path $edk "MdeModulePkg\Include"),
  (Join-Path $edk "UefiCpuPkg"), (Join-Path $edk "UefiCpuPkg\Include")
) | ForEach-Object { "-I$_" }

$clang = "C:\Program Files\LLVM\bin\clang.exe"
$files = Get-ChildItem $Repo -Filter *.c -File | Select-Object -ExpandProperty FullName
$common = @(
  "-fsyntax-only", "-target", "x86_64-pc-windows-msvc",
  "-fshort-wchar", "-fno-builtin", "-fno-strict-aliasing",
  "-Wall", "-Werror", "-Wno-array-bounds", "-include", "AutoGen.h",
  "-fno-common", "-Wno-parentheses-equality", "-Wno-tautological-compare",
  "-Wno-tautological-constant-out-of-range-compare", "-Wno-empty-body",
  "-Wno-varargs", "-Wno-unknown-warning-option", "-Wno-unaligned-access",
  "-Wno-microsoft-enum-forward-reference", "-fno-stack-protector",
  "-funsigned-char", "-Wno-address", "-Wno-shift-negative-value",
  "-Wno-unknown-pragmas", "-Wno-incompatible-library-redeclaration",
  "-Wno-null-dereference", "-mno-implicit-float", "-mms-bitfields",
  "-mno-stack-arg-probe", "-fno-omit-frame-pointer",
  "-D__GNUC__=4", "-D__GNUC_MINOR__=2", "-D__GNUC_PATCHLEVEL__=1", "-D__MINGW32__=1",
  "-m64", "-DEFIAPI=__attribute__((ms_abi))", "-mno-red-zone", "-mcmodel=small",
  "-mno-sse", "-mno-mmx", "-fno-lto", "-fno-unwind-tables",
  "-fno-asynchronous-unwind-tables"
)
$bad = 0
foreach ($f in $files) {
  $out = & $clang @common @inc $f 2>&1
  if ($LASTEXITCODE -ne 0) {
    $bad++
    Write-Host ("FAIL {0}" -f (Split-Path -Leaf $f))
    $out | Select-Object -First 20 | ForEach-Object { Write-Host "  $_" }
  }
}
if ($bad -eq 0) { Write-Host ("syntax OK: {0} files" -f $files.Count) } else { Write-Host ("{0} file(s) FAILED" -f $bad); exit 1 }
