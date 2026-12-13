# 2-CPU Clover S3 probe: build a worktree (private package), repack the S3
# container around it, run the recorded 2-CPU S3 recipe and print a verdict.
#
#   powershell -ExecutionPolicy Bypass -File tools\s3_2cpu_probe.ps1 -Tag <tag> [-Repo <dir>] [-NoBuild -Efi <efi>]
#
# The container recipe is the recorded one - bc_v28_clover.txt (2 vCPUs) +
# clover_n_s3_master.img + the S3 initrd inside bochstest\lb_master_s3.bin -
# so every build runs against an identical kernel/initrd and only the
# hypervisor blob changes.
#
# Verdict (the failure signature from the 2026-12-01 measurement):
#   GREEN : guest reached /init, printed S3INIT: WAKE-OK *and* CPU1 is up,
#           with no "CPU1 failed to report alive state" and no guest triple
#           fault in the hypervisor log.
#   RED   : WAKE-OK but CPU1 did not come up (the regression), or no WAKE-OK.
#
# Exit codes are `git bisect run` compatible:
#   0   GREEN (good)
#   1   RED-CPU1-LOST (bad - the regression signature)
#   125 RED-NO-WAKE or build failure (cannot decide -> bisect skip)
param(
    [string]$Tag = "",
    [string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe-bisect",
    [string]$Efi = "",
    [switch]$NoBuild,
    [int]$Seconds = 420
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
if ($Tag -eq "") {
    $Tag = (& git -C $Repo rev-parse --short HEAD).Trim()
    if ($LASTEXITCODE -ne 0) { throw "cannot derive a tag from $Repo" }
}
$edk  = Join-Path $root "edkenv\edk2"
$pkgSrc = Join-Path $edk "Sse42Hv"
$pkg    = Join-Path $edk "Sse42HvS3Bisect"
$lbBase = Join-Path $b "lb_master_s3.bin"
$lb     = Join-Path $b "lb_s3p_$Tag.bin"
$efiOut = Join-Path $b "Sse42HvDxe_s3p_$Tag.efi"

if (@(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'" -ErrorAction SilentlyContinue).Count -gt 0) {
    throw "refusing to start: a rig is already running"
}

$wall = [Diagnostics.Stopwatch]::StartNew()

if (-not $NoBuild) {
    # --- build the worktree in a private package (same flags as build_merge.ps1)
    if (Test-Path $pkg) { Remove-Item -Recurse -Force $pkg }
    Copy-Item $pkgSrc $pkg -Recurse
    $n = 0
    foreach ($e in @("*.c", "*.h", "*.S", "*.asm", "*.inf", "*.dsc", "*.dec")) {
        Get-ChildItem (Join-Path $Repo $e) -File | ForEach-Object {
            Copy-Item $_.FullName (Join-Path $pkg "Sse42HvDxe") -Force; $n++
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
        $moduleSrc = Join-Path (Join-Path $Repo "hw") $moduleDir
        if (Test-Path $moduleSrc) {
            Get-ChildItem $moduleSrc -File | ForEach-Object {
                Copy-Item $_.FullName (Join-Path $pkg "Sse42HvDxe") -Force
            }
        }
    }
    Get-ChildItem (Join-Path $Repo "Sse42HvSerialLib") -File | ForEach-Object {
        Copy-Item $_.FullName (Join-Path $pkg "Sse42HvSerialLib") -Force
    }
    foreach ($f in @((Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"), (Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.inf"))) {
        $t = [System.IO.File]::ReadAllText($f)
        [System.IO.File]::WriteAllText($f, $t.Replace("Sse42Hv/", "Sse42HvS3Bisect/"))
    }
    $dsc = Join-Path $pkg "Sse42HvDxe\Sse42HvDxe.dsc"
    $txt = [System.IO.File]::ReadAllText($dsc)
    $txt = $txt.Replace("OUTPUT_DIRECTORY               = Build/Sse42Hv", "OUTPUT_DIRECTORY               = Build/Sse42HvS3Bisect")
    $txt = [regex]::Replace($txt, "(PcdSse42HvLinuxDropIoApic\|)(TRUE|FALSE)", '${1}TRUE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvForceX2ApicPlatform\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvHideSse41\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvTestTriggerS3\|)(TRUE|FALSE)", '${1}FALSE')
    # rig profile: the multi-vCPU S3 arm is test-only; older commits have no such PCD
    $txt = [regex]::Replace($txt, "(PcdSse42HvKvmCompat\|)(TRUE|FALSE)", '${1}FALSE')
    $txt = [regex]::Replace($txt, "(PcdSse42HvCpuGateFault\|)(0|1)", '${1}0')
    [System.IO.File]::WriteAllText($dsc, $txt)

    $env:WORKSPACE       = $edk
    $env:EDK_TOOLS_PATH  = Join-Path $edk "BaseTools"
    $env:BASE_TOOLS_PATH = $env:EDK_TOOLS_PATH
    $env:CONF_PATH       = Join-Path $edk "Conf"
    $env:PYTHON_COMMAND  = "python"
    $env:PYTHONPATH      = Join-Path $edk "BaseTools\Source\Python"
    $env:PATH = (Join-Path $root "tools\nasm-3.02") + ";" + (Join-Path $edk "BaseTools\Bin\Win32") +
                ";C:\Program Files\LLVM\bin;C:\Program Files (x86)\Sysprogs\VisualGDB;" +
                (Join-Path $edk "BaseTools\BinWrappers\WindowsLike") + ";" + $env:PATH
    $env:EDK_NO_MP = "1"
    $log = Join-Path $edk "build_s3p_$Tag.txt"
    Push-Location $edk
    cmd /c "python -u BaseTools\Source\Python\build\build.py -p Sse42HvS3Bisect\Sse42HvDxe\Sse42HvDxe.dsc -a X64 -t CLANGPDB -b RELEASE -n 4 > `"$log`" 2>&1"
    $rc = $LASTEXITCODE
    Pop-Location
    $built = Join-Path $edk "Build\Sse42HvS3Bisect\RELEASE_CLANGPDB\X64\Sse42HvDxe.efi"
    $failedMark = (Test-Path $log) -and ((Get-Content $log -Tail 60 | Select-String -SimpleMatch '- Failed -').Count -gt 0)
    if ($rc -ne 0 -or $failedMark -or -not (Test-Path $built)) {
        Write-Output "BUILD FAILED ($Tag) rc=$rc failedMark=$failedMark"
        if (Test-Path $log) { Get-Content $log -Tail 20 }
        Write-Output "VERDICT: BUILD-FAILED"
        exit 125
    }
    Copy-Item $built $efiOut -Force
} else {
    if ($Efi -eq "") { throw "-NoBuild needs -Efi" }
    Copy-Item (Join-Path $b $Efi) $efiOut -Force
}
$buildWall = [Math]::Round($wall.Elapsed.TotalSeconds, 1)

# --- repack the recorded S3 container around this build
python (Join-Path $root "tools\repack_container.py") $lbBase $efiOut $lb | Out-Null
if ($LASTEXITCODE -ne 0) { throw "repack failed" }

# --- run the recorded 2-CPU S3 recipe
& powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $b "run_master.ps1") `
    -Mode Clover -Tag $Tag -Seconds $Seconds -Lb (Split-Path $lb -Leaf) `
    -Efi (Split-Path $efiOut -Leaf) -StopMarker "S3INIT: WAKE-OK,S3INIT: FAIL,Kernel panic" `
    -Master clover_n_s3_master.img -BaseConfig bc_v28_clover.txt 2>&1 | Out-Null
$runWall = [Math]::Round($wall.Elapsed.TotalSeconds - $buildWall, 1)

$com1 = Join-Path $b "com1_master_$Tag.out"
$com2 = Join-Path $b "com2_master_$Tag.out"
function Hits([string]$path, [string]$pat) {
    if (-not (Test-Path $path)) { return 0 }
    return @(Select-String -Path $path -Pattern $pat -SimpleMatch -ErrorAction SilentlyContinue).Count
}
$init     = Hits $com1 "/init"
$wakeOk   = Hits $com1 "S3INIT: WAKE-OK"
$cpu1up   = Hits $com1 "CPU1 is up"
$lost     = Hits $com1 "CPU1 failed to report alive state"
$booted2  = Hits $com1 "smp: Brought up 1 node, 2 CPUs"
$triple   = Hits $com2 "triple fault contained"
$tripleGF = Hits $com2 "GUEST TRIPLE FAULT"
$katPass  = Hits $com2 "[KAT] PASS"
$katFail  = Hits $com2 "[KAT] FAIL"
$efiSha   = (Get-FileHash $efiOut -Algorithm SHA256).Hash
$imgSha   = (Get-FileHash (Join-Path $b "clover_n_s3_master.img") -Algorithm SHA256).Hash

$green = ($wakeOk -gt 0) -and ($cpu1up -gt 0) -and ($lost -eq 0) -and ($triple -eq 0) -and ($katFail -eq 0)
$verdict = if ($green) { "GREEN" } elseif ($wakeOk -gt 0) { "RED-CPU1-LOST" } else { "RED-NO-WAKE" }

Write-Output ("=== tag={0} build_wall={1}s run_wall={2}s ===" -f $Tag, $buildWall, $runWall)
Write-Output ("    efi={0} sha256={1}" -f (Split-Path $efiOut -Leaf), $efiSha)
Write-Output ("    container={0} base_sha256={1}" -f (Split-Path $lb -Leaf), $imgSha)
Write-Output ("    /init={0} smp2={1} WAKE-OK={2} CPU1isup={3} CPU1lost={4} triple={5} guestTF={6} KAT={7}/{8}" -f `
    $init, $booted2, $wakeOk, $cpu1up, $lost, $triple, $tripleGF, $katPass, $katFail)
Write-Output ("VERDICT: {0}" -f $verdict)
# git bisect run contract: 0 = good, 1 = bad, 125 = cannot decide (skip).
if ($verdict -eq "GREEN") { exit 0 }
if ($verdict -eq "RED-CPU1-LOST") { exit 1 }
exit 125
