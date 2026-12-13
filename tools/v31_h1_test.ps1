# H-1 forced-HLT-park experiment (test-only artifact, never committed).
#
# The rigs report IA32_VMX_MISC bit 8 = 1, so VmxMiscWaitForSipiHw is TRUE and
# the H-1 branch (INIT while a self-started AP is parked) takes the
# keep-the-park path - the HLT-park fall-through the H-1 fix adds is NOT
# exercised by any normal rig run.  This script builds a throwaway driver with
# that capability bit forced to 0 (the Wolfdale/Penryn configuration the fix is
# for) and runs the Clover 2-CPU /init rig on it:
#
#   with the H-1 fix : the INIT kick falls through to the 2 -> 3 launch claim,
#                      so CPU1 comes up and Linux reports 2 CPUs;
#   without it       : HandleInit swallows the INIT and re-parks CPU1 in HLT,
#                      so Linux reports 1 CPU.
#
#   powershell -ExecutionPolicy Bypass -File tools\v31_h1_test.ps1 [-Baseline]
#
# -Baseline builds the same forced-bit driver from master (1a750d0) instead of
# the v31-critical tree, for the discriminating A/B.
param(
    [switch]$Baseline
)
$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$edk  = Join-Path $root "edkenv\edk2"
$nasm = Join-Path $root "tools\nasm-3.02"
$make = "C:\Program Files (x86)\Sysprogs\VisualGDB"
$b    = Join-Path $root "bochstest"
$pkg  = Join-Path $edk "Sse42HvV31"
$src  = Join-Path $pkg "Sse42HvDxe\VmxHost.c"

$busy = @(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'" -ErrorAction SilentlyContinue)
if ($busy.Count -gt 0) { throw "refusing: a rig is running" }

# 1) fresh private package + sources (from the tree under test)
$repo = Join-Path $root "work\Sse42HvDxe-v31"
if ($Baseline) { $repo = Join-Path $root "work\Sse42HvDxe-v30" }
if (-not (Test-Path (Join-Path $repo "VmxHost.c"))) { throw "missing source tree: $repo" }
if (Test-Path $pkg) { Remove-Item -Recurse -Force $pkg }
Copy-Item (Join-Path $edk "Sse42Hv") $pkg -Recurse
foreach ($e in @("*.c","*.h","*.S","*.asm","*.inf","*.dsc","*.dec")) {
    Get-ChildItem (Join-Path $repo $e) -File | ForEach-Object { Copy-Item $_.FullName (Join-Path $pkg "Sse42HvDxe") -Force }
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
Get-ChildItem (Join-Path $repo "Sse42HvSerialLib") -File | ForEach-Object { Copy-Item $_.FullName (Join-Path $pkg "Sse42HvSerialLib") -Force }
foreach ($f in @((Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"), (Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.inf"))) {
    $t = [System.IO.File]::ReadAllText($f); $t = $t.Replace("Sse42Hv/", "Sse42HvV31/"); [System.IO.File]::WriteAllText($f, $t)
}

# 2) LinuxDropIoApic=TRUE (Linux rig) + OutputDir, then force the capability bit
$dsc = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
$txt = [System.IO.File]::ReadAllText($dsc)
$txt = $txt.Replace("OUTPUT_DIRECTORY               = Build/Sse42Hv", "OUTPUT_DIRECTORY               = Build/Sse42HvV31")
$txt = [regex]::Replace($txt, "(PcdSse42HvLinuxDropIoApic\|)(TRUE|FALSE)", '${1}TRUE')
$txt = [regex]::Replace($txt, "(PcdSse42HvForceX2ApicPlatform\|)(TRUE|FALSE)", '${1}FALSE')
$txt = [regex]::Replace($txt, "(PcdSse42HvHideSse41\|)(TRUE|FALSE)", '${1}FALSE')
$txt = [regex]::Replace($txt, "(PcdSse42HvTestTriggerS3\|)(TRUE|FALSE)", '${1}FALSE')
$txt = [regex]::Replace($txt, "(PcdSse42HvKvmCompat\|)(TRUE|FALSE)", '${1}FALSE')
[System.IO.File]::WriteAllText($dsc, $txt)

$vt = [System.IO.File]::ReadAllText($src)
$forced = "    gVmxHostBlock.VmxMiscWaitForSipiHw = FALSE;   // V31 H-1 TEST: forced HLT-park (Wolfdale)"
$patterns = @(
  "    gVmxHostBlock.VmxMiscWaitForSipiHw =`r`n      (BOOLEAN)((VmxMisc & BIT8) != 0);",
  "    gVmxHostBlock.VmxMiscWaitForSipiHw =`n      (BOOLEAN)((VmxMisc & BIT8) != 0);"
)
$vt2 = $vt
foreach ($p in $patterns) { if ($vt2 -eq $vt) { $vt2 = $vt.Replace($p, $forced) } }
if ($vt2 -eq $vt) { throw "could not patch the VmxMiscWaitForSipiHw assignment" }
[System.IO.File]::WriteAllText($src, $vt2)
Write-Host "patched: VmxMiscWaitForSipiHw forced FALSE ($(if ($Baseline) { 'master baseline' } else { 'v31-critical' }))"

# 3) build
$env:WORKSPACE = $edk; $env:EDK_TOOLS_PATH = Join-Path $edk "BaseTools"; $env:BASE_TOOLS_PATH = $env:EDK_TOOLS_PATH
$env:CONF_PATH = Join-Path $edk "Conf"; $env:PYTHON_COMMAND = "python"; $env:PYTHONPATH = Join-Path $edk "BaseTools\Source\Python"
$env:PATH = "$nasm;" + (Join-Path $edk "BaseTools\Bin\Win32") + ";C:\Program Files\LLVM\bin;$make;" + (Join-Path $edk "BaseTools\BinWrappers\WindowsLike") + ";" + $env:PATH
$env:EDK_NO_MP = "1"
Push-Location $edk
cmd /c "python -u BaseTools\Source\Python\build\build.py -p Sse42HvV31\Sse42HvDxe\Sse42HvDxe.dsc -a X64 -t CLANGPDB -b RELEASE -n 4 > build_v31_hlt.txt 2>&1"
$rc = $LASTEXITCODE
Pop-Location
$efi = Join-Path $edk "Build\Sse42HvV31\RELEASE_CLANGPDB\X64\Sse42HvDxe.efi"
if ($rc -ne 0 -or -not (Test-Path $efi)) { Get-Content (Join-Path $edk "build_v31_hlt.txt") -Tail 30; throw "H-1 test build failed" }
$suffix = if ($Baseline) { "hltbase" } else { "hlt" }
$dst = Join-Path $b "Sse42HvDxe_v31$suffix.efi"
Copy-Item $efi $dst -Force
Write-Host ("driver: {0}  sha256={1}" -f $dst, (Get-FileHash $dst -Algorithm SHA256).Hash)

# 4) container + rig run
& python (Join-Path $root "tools\repack_container.py") (Join-Path $b "lb_v30.bin") $dst (Join-Path $b "lb_v31$suffix.bin")
if ($LASTEXITCODE -ne 0) { throw "repack failed" }
$tag = if ($Baseline) { "v31hltbase" } else { "v31hlt" }
& powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_v31.ps1") -Mode Clover -Tag $tag `
    -Lb "lb_v31$suffix.bin" -Efi "Sse42HvDxe_v31$suffix.efi" -StopMarker "Run /init,Kernel panic" -Seconds 360
Write-Host "=== H-1 forced-park result ($tag): look for 'smp: Brought up ... 2 CPUs' vs '1 CPUs' ==="
if (Test-Path (Join-Path $b "com1_v31_$tag.out")) {
    Select-String -Path (Join-Path $b "com1_v31_$tag.out") -Pattern 'Brought up|CPU1|failed to report alive|smp:' |
        Select-Object -Last 6 | ForEach-Object { $_.Line }
}
