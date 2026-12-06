# V31 verification: private build + private containers + rig runs.
#
#   powershell -ExecutionPolicy Bypass -File tools\verify_v31.ps1 -Build
#   powershell -ExecutionPolicy Bypass -File tools\verify_v31.ps1 -Rigs
#   powershell -ExecutionPolicy Bypass -File tools\verify_v31.ps1 -Win -N 3
#
# Every file used here is private to v31-critical: package Sse42HvV31,
# containers lb_v31*.bin, driver Sse42HvDxe_v31*.efi, runner run_v31.ps1,
# evidence symbols\kd\v31_<tag>\.  Shared masters (lb_v30*.bin, OVMF_z.fd,
# flash_z_master.fd, clover_*_master.img, tmp\kd\winpe_usb4*.img, OVMFW.fd)
# are only READ.
param(
    [switch]$Build,
    [switch]$Rigs,
    [switch]$Win,
    [switch]$WinKD,
    [switch]$WinNo41,
    [int]$N = 3,
    [string]$Only = ""
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
$sym  = Join-Path $root "symbols\kd"
$py   = "python"

$busy = @(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'" -ErrorAction SilentlyContinue)
if ($busy.Count -gt 0) {
    $busy | ForEach-Object { Write-Host ("BUSY bochs pid={0}" -f $_.ProcessId) }
    throw "refusing to run: another bochs.exe is active"
}

if ($Build) {
    foreach ($p in @("prod", "lin", "x2apic", "winno41")) {
        & powershell -ExecutionPolicy Bypass -File (Join-Path $root "tools\build_v31.ps1") -Target RELEASE -Profile $p
        if ($LASTEXITCODE -ne 0) { throw "build profile $p failed" }
    }

    $pairs = @(
        @("lb_v30.bin",    "Sse42HvDxe_v31lin.efi",    "lb_v31lin.bin"),
        @("lb_v30s3.bin",  "Sse42HvDxe_v31lin.efi",    "lb_v31s3.bin"),
        @("lb_v30.bin",    "Sse42HvDxe_v31x2apic.efi", "lb_v31x2.bin"),
        @("lb_v30win.bin", "Sse42HvDxe_v31prod.efi",   "lb_v31win.bin"),
        @("lb_v30win.bin", "Sse42HvDxe_v31winno41.efi","lb_v31no41.bin")
    )
    foreach ($t in $pairs) {
        & $py (Join-Path $root "tools\repack_container.py") `
            (Join-Path $b $t[0]) (Join-Path $b $t[1]) (Join-Path $b $t[2])
        if ($LASTEXITCODE -ne 0) { throw "repack $($t[2]) failed" }
    }
    Get-ChildItem $b -Filter "lb_v31*.bin" | ForEach-Object {
        "container: {0}  {1:N0} B  sha256={2}" -f $_.Name, $_.Length,
            (Get-FileHash $_.FullName -Algorithm SHA256).Hash
    }
}

function RunLinuxRig {
    param([string]$Name, [string]$Tag, [string[]]$RunnerArgs)
    if ($Only -ne "" -and $Only -ne $Tag) { return }
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $outFile = Join-Path $b "verify_v31_$Tag.out"
    & powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_v31.ps1") @RunnerArgs 2>&1 |
        Tee-Object -FilePath $outFile | Out-Host
    $sw.Stop()
    $dir = Join-Path $sym "v31_$Tag"
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    Get-ChildItem $b -File -Filter "*v31*$Tag*" -ErrorAction SilentlyContinue |
        Copy-Item -Destination $dir -Force
    if (Test-Path $outFile) { Copy-Item $outFile $dir -Force }
    ("=== {0} ({1}): wall {2:N1}s" -f $Name, $Tag, $sw.Elapsed.TotalSeconds) |
        Tee-Object -FilePath (Join-Path $dir "WALL.txt") -Append
}

if ($Rigs) {
    # 1) OVMF 2 CPU /init (Linux lifeboat, xAPIC profile).
    RunLinuxRig "OVMF 2CPU /init" "v31ovmf" @("-Mode","Ovmf","-Tag","v31ovmf","-Lb","lb_v31lin.bin",
        "-Efi","Sse42HvDxe_v31lin.efi","-StopMarker","Run /init,Kernel panic","-Seconds","360")

    # 2) Clover 2 CPU /init (Linux lifeboat, xAPIC profile).
    RunLinuxRig "Clover 2CPU /init" "v31clover" @("-Mode","Clover","-Tag","v31clover","-Lb","lb_v31lin.bin",
        "-Efi","Sse42HvDxe_v31lin.efi","-StopMarker","Run /init,Kernel panic","-Seconds","360")

    # 3) Clover 1 CPU S3 (legacy wake chain): C-1/H-1/H-2 touch S3 + the EBS path.
    RunLinuxRig "Clover 1CPU S3" "v31s3" @("-Mode","Clover","-Tag","v31s3","-BaseConfig","bc_v28_clover1.txt",
        "-Master","clover_n_s3_master.img","-Lb","lb_v31s3.bin","-Efi","Sse42HvDxe_v31lin.efi",
        "-StopMarker","S3INIT: WAKE-OK,S3INIT: FAIL,Kernel panic","-Seconds","420")

    # 4) OVMF 2 CPU /init with ForceX2ApicPlatform=TRUE: H-5/C-4 touch CPUID.
    RunLinuxRig "OVMF 2CPU /init x2APIC" "v31x2" @("-Mode","Ovmf","-Tag","v31x2",
        "-Lb","lb_v31x2.bin","-Efi","Sse42HvDxe_v31x2apic.efi",
        "-StopMarker","Run /init,Kernel panic","-Seconds","360")
}

if ($Win) {
    #
    # Primary Windows arm: NON-KD control media + settled-frame capture.  The
    # KD client has a reproducible "second load-symbols stop never continues"
    # flake (gpr-bracket, v31 handoff), and the campaign already showed the
    # non-KD media reproduces the 0xD1/CI.dll BSOD byte-identically
    # (raw A0A90532..., PNG EE5385...).  The crash is detected from the frame,
    # not from a debugger.
    #
    for ($i = 1; $i -le $N; $i++) {
        $tag = "v31w$i"
        if ($Only -ne "" -and $Only -ne $tag) { continue }
        $sw = [Diagnostics.Stopwatch]::StartNew()
        & powershell -ExecutionPolicy Bypass -File (Join-Path $b "vga_cap_run.ps1") `
            -Tag $tag -Seconds 900 -Config "bc_w_run_shell3.txt" `
            -Img "winpe_usb4_ctl.img" -LoadFile "lb_v31win.bin" `
            -Geom "1280x800x32,0xC0000000" -OutRoot "symbols\kd" 2>&1 | Out-Host
        $sw.Stop()
        ("=== Windows {0} (non-KD): wall {1:N1}s" -f $tag, $sw.Elapsed.TotalSeconds) |
            Tee-Object -FilePath (Join-Path (Join-Path $sym $tag) "WALL.txt") -Append
    }
}

if ($WinKD) {
    #
    # Optional KD arm, same rig + media as the campaign's ab_a*/ab_b* runs.
    #
    for ($i = 1; $i -le $N; $i++) {
        $tag = "v31k$i"
        if ($Only -ne "" -and $Only -ne $tag) { continue }
        & powershell -ExecutionPolicy Bypass -File (Join-Path $b "ab_run.ps1") `
            -Tag $tag -Seconds 900 -Container "lb_v31win.bin" 2>&1 | Out-Host
    }
}

if ($WinNo41) {
    $tag = "v31w41"
    & powershell -ExecutionPolicy Bypass -File (Join-Path $b "ab_run.ps1") `
        -Tag $tag -Seconds 600 -Container "lb_v31no41.bin" 2>&1 | Out-Host
}
