# PRIVATE build/package helper for the regress-f investigation.
# Syncs the repo driver sources into the EDK2 package tree, rebuilds RELEASE,
# and packages a private container lb_r.bin from lb_a.bin (kernel/initrd kept
# byte-for-byte, only the hypervisor payload substituted).
#   powershell -ExecutionPolicy Bypass -File bochstest\r_build.ps1 [-Tag head] [-Target RELEASE]
param(
  [string]$Tag = "head",
  [string]$Target = "RELEASE"
)
$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
$repo = Join-Path $root "work\Sse42HvDxe"
$pkg  = Join-Path $root "edkenv\edk2\Sse42Hv"

$head = (& git -C $repo rev-parse --short HEAD).Trim()
$dirty = @(& git -C $repo status --porcelain).Count
"build: repo HEAD={0} dirty={1}" -f $head, $dirty

foreach ($e in @("*.c", "*.h", "*.S", "*.asm", "*.inf", "*.dsc", "*.dec")) {
  Get-ChildItem (Join-Path $repo $e) -File | ForEach-Object {
    Copy-Item $_.FullName (Join-Path $pkg "Sse42HvDxe") -Force
  }
}
#
# The driver is modular: hw/vmx/, hw/emu/, hw/cpuid/, hw/s3/, hw/guest/,
# hw/platform/, hw/gfx/ and the AMD-V backend in hw/svm/.  EDK II modules
# have no subdirectories and the INF lists bare names, so every module
# tree is staged flat next to the root sources (the rule
# .github/scripts/build-profiles.ps1 uses).  A tree this checkout does not
# have is skipped, so a partial tree still builds the modules it has.
foreach ($moduleDir in @("vmx", "emu", "cpuid", "s3", "guest", "platform", "gfx", "svm")) {
    $moduleSrc = Join-Path (Join-Path $repo "hw") $moduleDir
    if (Test-Path $moduleSrc) {
        Get-ChildItem $moduleSrc -File | ForEach-Object {
            Copy-Item $_.FullName (Join-Path $pkg "Sse42HvDxe") -Force
        }
    }
}
Get-ChildItem (Join-Path $repo "Sse42HvSerialLib") -File | ForEach-Object {
  Copy-Item $_.FullName (Join-Path $pkg "Sse42HvSerialLib") -Force
}
Copy-Item (Join-Path $repo "harness\SelfTest.c")        (Join-Path $pkg "SelfTest") -Force
Copy-Item (Join-Path $repo "harness\SelfTest.inf")      (Join-Path $pkg "SelfTest") -Force
Copy-Item (Join-Path $repo "harness\BootProtocolAsm.S") (Join-Path $pkg "SelfTest") -Force

Remove-Item (Join-Path $root "out\Sse42HvDxe_$Target.efi") -ErrorAction SilentlyContinue
& powershell -ExecutionPolicy Bypass -File (Join-Path $root "tools\build_efi.ps1") -Target $Target | Out-Null
$efi = Join-Path $root "out\Sse42HvDxe_$Target.efi"
if (-not (Test-Path $efi)) { throw "build produced no $efi (see edkenv\edk2\build_$Target.txt)" }
$hv = [System.IO.File]::ReadAllBytes($efi)
Copy-Item $efi (Join-Path $b "hv_r_$Tag.efi") -Force

$base = Join-Path $b "lb_a.bin"
$bytes = [System.IO.File]::ReadAllBytes($base)
$hvOld = [BitConverter]::ToUInt32($bytes, 4)
$kLen  = [BitConverter]::ToUInt32($bytes, 8)
$iLen  = [BitConverter]::ToUInt32($bytes, 12)
$tail  = New-Object byte[] ($kLen + $iLen)
[Array]::Copy($bytes, (16 + $hvOld), $tail, 0, ($kLen + $iLen))

$outC = Join-Path $b "lb_r_$Tag.bin"
$fs = [System.IO.File]::Create($outC)
try {
  $fs.Write([System.Text.Encoding]::ASCII.GetBytes("SSE4"), 0, 4)
  $hdr = New-Object byte[] 12
  [Array]::Copy([BitConverter]::GetBytes([UInt32]$hv.Length), 0, $hdr, 0, 4)
  [Array]::Copy([BitConverter]::GetBytes([UInt32]$kLen), 0, $hdr, 4, 4)
  [Array]::Copy([BitConverter]::GetBytes([UInt32]$iLen), 0, $hdr, 8, 4)
  $fs.Write($hdr, 0, 12); $fs.Write($hv, 0, $hv.Length); $fs.Write($tail, 0, $tail.Length)
} finally { $fs.Dispose() }

# what lb_f.bin (the container the failing capture used) carries as payload
$f = [System.IO.File]::ReadAllBytes((Join-Path $b "lb_f.bin"))
$fHvSize = [BitConverter]::ToUInt32($f, 4)
$fHash = [BitConverter]::ToString(
  [System.Security.Cryptography.SHA256]::HashData($f, 16, $fHvSize)) -replace "-", ""

"driver   : {0}  {1:N0} B  sha256={2}" -f $efi, $hv.Length, (Get-FileHash $efi -Algorithm SHA256).Hash
"container: {0}  {1:N0} B  sha256={2}" -f $outC, (Get-Item $outC).Length, (Get-FileHash $outC -Algorithm SHA256).Hash
"lb_f.bin payload: {0:N0} B sha256={1}" -f $fHvSize, $fHash
"payload match with lb_f.bin: {0}" -f ($fHash -eq ((Get-FileHash $efi -Algorithm SHA256).Hash))
