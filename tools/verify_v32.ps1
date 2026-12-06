# V32 verification: private build + private containers + rig runs + Windows A/B.
#
#   powershell -ExecutionPolicy Bypass -File tools\verify_v32.ps1 -Build
#   powershell -ExecutionPolicy Bypass -File tools\verify_v32.ps1 -Rigs [-Only <tag>]
#   powershell -ExecutionPolicy Bypass -File tools\verify_v32.ps1 -Win -N 3 [-Only <tag>]
#   powershell -ExecutionPolicy Bypass -File tools\verify_v32.ps1 -WinBase -N 3
#
# Every file used here is private to v32: package Sse42HvV32 (build_v32.ps1),
# containers lb_v32*.bin, driver Sse42HvDxe_v32*.efi, runner run_v32.ps1,
# configs bc_v32_<tag>.txt, evidence symbols\kd\v32_<tag>\ and
# symbols\kd\<tag>\ for the VGA captures.  Shared masters (lb_master_lin.bin,
# lb_master_s3.bin, lb_v30win.bin, OVMF_z.fd, flash_z_master.fd,
# clover_*_master.img, winpe_usb4_ctl.img, bc_v28_*.txt) are only READ.
param(
    [switch]$Build,
    [switch]$Rigs,
    [switch]$Win,
    [switch]$WinBase,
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
    $t0 = Get-Date
    foreach ($p in @("prod", "diag", "lin")) {
        & powershell -ExecutionPolicy Bypass -File (Join-Path $root "tools\build_v32.ps1") -Target RELEASE -Profile $p
        if ($LASTEXITCODE -ne 0) { throw "build profile $p failed" }
    }
    # Baseline arm: pristine master (329eaf8) with the repo's own PCDs, for the
    # Windows A/B control.  No PCD rewrites in build_v32's "base" profile.
    & powershell -ExecutionPolicy Bypass -File (Join-Path $root "tools\build_v32.ps1") -Target RELEASE -Profile base `
        -Repo (Join-Path $root "work\Sse42HvDxe-v32base")
    if ($LASTEXITCODE -ne 0) { throw "build profile base failed" }
    Write-Output ("builds wall={0:N1}s" -f ((Get-Date) - $t0).TotalSeconds)

    $pairs = @(
        @("lb_master_lin.bin", "Sse42HvDxe_v32lin.efi",  "lb_v32_lin.bin"),
        @("lb_master_lin.bin", "Sse42HvDxe_v32diag.efi", "lb_v32_diag.bin"),
        @("lb_master_s3.bin",  "Sse42HvDxe_v32lin.efi",  "lb_v32_s3.bin"),
        @("lb_v30win.bin",     "Sse42HvDxe_v32prod.efi", "lb_v32_win.bin"),
        @("lb_v30win.bin",     "Sse42HvDxe_v32base.efi", "lb_v32_basewin.bin"),
        @("lb_master_lin.bin", "Sse42HvDxe_v32base.efi", "lb_v32_baselin.bin"),
        @("lb_master_s3.bin",  "Sse42HvDxe_v32base.efi", "lb_v32_bases3.bin")
    )
    foreach ($t in $pairs) {
        & $py (Join-Path $root "tools\repack_container.py") `
            (Join-Path $b $t[0]) (Join-Path $b $t[1]) (Join-Path $b $t[2])
        if ($LASTEXITCODE -ne 0) { throw "repack $($t[2]) failed" }
    }
    Get-ChildItem $b -Filter "lb_v32*.bin" | ForEach-Object {
        "container: {0}  {1:N0} B  sha256={2}" -f $_.Name, $_.Length,
            (Get-FileHash $_.FullName -Algorithm SHA256).Hash
    }
}

function RunRig {
    param([string]$Name, [string]$Tag, [string[]]$RunnerArgs)
    if ($Only -ne "" -and $Only -ne $Tag) { return }
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $outFile = Join-Path $b "verify_v32_$Tag.out"
    & powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_v32.ps1") @RunnerArgs 2>&1 |
        Tee-Object -FilePath $outFile | Out-Host
    $sw.Stop()
    $dir = Join-Path $sym "v32_$Tag"
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    Get-ChildItem $b -File -Filter "*v32*$Tag*" -ErrorAction SilentlyContinue |
        Copy-Item -Destination $dir -Force
    if (Test-Path $outFile) { Copy-Item $outFile $dir -Force }
    ("=== {0} ({1}): wall {2:N1}s" -f $Name, $Tag, $sw.Elapsed.TotalSeconds) |
        Tee-Object -FilePath (Join-Path $dir "WALL.txt") -Append
}

if ($Rigs) {
    # 1) OVMF 2 CPU /init (Linux lifeboat, prod PCDs).
    RunRig "OVMF 2CPU /init" "ovmf" @("-Mode","Ovmf","-Tag","ovmf","-Lb","lb_v32_lin.bin",
        "-Efi","Sse42HvDxe_v32lin.efi","-StopMarker","Run /init,Kernel panic","-Seconds","360")

    # 2) Clover 2 CPU /init (Linux lifeboat, prod PCDs).
    RunRig "Clover 2CPU /init" "clover" @("-Mode","Clover","-Tag","clover","-Lb","lb_v32_lin.bin",
        "-Efi","Sse42HvDxe_v32lin.efi","-StopMarker","Run /init,Kernel panic","-Seconds","360")

    # 3) Clover 1 CPU S3 (WAKE-OK regression guard).
    RunRig "Clover 1CPU S3" "s3" @("-Mode","Clover","-Tag","s3","-BaseConfig","bc_v28_clover1.txt",
        "-Master","clover_n_s3_master.img","-Lb","lb_v32_s3.bin","-Efi","Sse42HvDxe_v32lin.efi",
        "-StopMarker","S3INIT: WAKE-OK,S3INIT: FAIL,Kernel panic","-Seconds","420")

    # 4) Diag OVMF 2 CPU /init: prints the exit heartbeat, the root-RFLAGS.IF
    #    counter and the KAT PASS/FAIL counts on COM2 (A1 premise evidence).
    RunRig "OVMF 2CPU diag" "diagovmf" @("-Mode","Ovmf","-Tag","diagovmf","-Lb","lb_v32_diag.bin",
        "-Efi","Sse42HvDxe_v32diag.efi","-StopMarker","Run /init,Kernel panic","-Seconds","360")

    # 5) Diag Clover 2 CPU /init (same, on the other firmware).
    RunRig "Clover 2CPU diag" "diagclover" @("-Mode","Clover","-Tag","diagclover","-Lb","lb_v32_diag.bin",
        "-Efi","Sse42HvDxe_v32diag.efi","-StopMarker","Run /init,Kernel panic","-Seconds","360")
}

function RunWinArm {
    param([string]$Prefix, [string]$Lb, [string]$Efi, [int]$Count)
    for ($i = 1; $i -le $Count; $i++) {
        $tag = "{0}{1}" -f $Prefix, $i
        if ($Only -ne "" -and $Only -ne $tag) { continue }
        $sw = [Diagnostics.Stopwatch]::StartNew()
        & powershell -ExecutionPolicy Bypass -File (Join-Path $b "vga_cap_run.ps1") `
            -Tag $tag -Seconds 900 -Config "bc_w_run_shell3.txt" `
            -Img "winpe_usb4_ctl.img" -LoadFile $Lb `
            -Geom "1280x800x32,0xC0000000" -OutRoot "symbols\kd" 2>&1 | Out-Host
        $sw.Stop()
        $dir = Join-Path $sym $tag
        New-Item -ItemType Directory -Force -Path $dir | Out-Null
        ("=== Windows {0} ({1}): wall {2:N1}s" -f $tag, $Efi, $sw.Elapsed.TotalSeconds) |
            Tee-Object -FilePath (Join-Path $dir "WALL.txt") -Append
        $meta = Get-ChildItem $dir -Filter "vgacap_*.meta.txt" -ErrorAction SilentlyContinue |
                  Select-Object -First 1
        if ($meta) {
            $v = Select-String -Path $meta.FullName -Pattern '^crash_verdict' -ErrorAction SilentlyContinue
            if ($v) { $v.Line }
        }
    }
}

if ($Win) {
    RunWinArm -Prefix "v32a" -Lb "lb_v32_win.bin" -Efi "Sse42HvDxe_v32prod.efi (A1+A2)" -Count $N
}
if ($WinBase) {
    RunWinArm -Prefix "v32b" -Lb "lb_v32_basewin.bin" -Efi "Sse42HvDxe_v32base.efi (master 329eaf8)" -Count $N
}
