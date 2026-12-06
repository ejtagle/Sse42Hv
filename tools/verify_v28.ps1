# V28 verification: private build + private containers + four rig runs.
#
#   powershell -ExecutionPolicy Bypass -File tools\verify_v28.ps1 -Build
#   powershell -ExecutionPolicy Bypass -File tools\verify_v28.ps1 -Rigs
#
# Every file used here is private to v28-verify: package Sse42HvV28, containers
# lb_v28*.bin (repacked from the shared lb_v30*.bin kernel/initrd payloads with
# the v28 driver blob), images OVMF_v28.fd / flash_v28.fd / clover_v28.img and
# *_v28_* logs.  Shared masters are only READ.  Refuses to run while another
# bochs.exe exists (the reproduction campaign owns the rig otherwise).
param(
    [switch]$Build,
    [switch]$Rigs,
    [string]$Only = ""
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
$out  = Join-Path $root "out"
$sym  = Join-Path $root "symbols\kd"

$busy = @(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'" -ErrorAction SilentlyContinue)
if ($busy.Count -gt 0) {
    $busy | ForEach-Object { Write-Host ("BUSY bochs pid={0}" -f $_.ProcessId) }
    throw "refusing to run: another bochs.exe is active"
}

if ($Build) {
    & powershell -ExecutionPolicy Bypass -File (Join-Path $root "tools\build_v28.ps1") -Target RELEASE -Profile x2apic
    if ($LASTEXITCODE -ne 0) { throw "x2apic build failed" }
    & powershell -ExecutionPolicy Bypass -File (Join-Path $root "tools\build_v28.ps1") -Target RELEASE -Profile prod
    if ($LASTEXITCODE -ne 0) { throw "prod build failed" }

    # Containers: replace only the hypervisor blob, kernel/initrd untouched.
    & python (Join-Path $root "tools\repack_container.py") `
        (Join-Path $b "lb_v30.bin") (Join-Path $b "Sse42HvDxe_v28lin.efi") (Join-Path $b "lb_v28.bin")
    if ($LASTEXITCODE -ne 0) { throw "repack normal container failed" }
    & python (Join-Path $root "tools\repack_container.py") `
        (Join-Path $b "lb_v30s3.bin") (Join-Path $b "Sse42HvDxe_v28lin.efi") (Join-Path $b "lb_v28s3.bin")
    if ($LASTEXITCODE -ne 0) { throw "repack S3 container failed" }
    & python (Join-Path $root "tools\repack_container.py") `
        (Join-Path $b "lb_v30.bin") (Join-Path $b "Sse42HvDxe_v28x2apic.efi") (Join-Path $b "lb_v28x2.bin")
    if ($LASTEXITCODE -ne 0) { throw "repack x2APIC container failed" }
    Get-ChildItem $b -Filter "lb_v28*.bin" | ForEach-Object {
        "container: {0}  {1:N0} B  sha256={2}" -f $_.Name, $_.Length,
            (Get-FileHash $_.FullName -Algorithm SHA256).Hash
    }
}

function RunRig {
    param([string]$Name, [string]$Tag, [string[]]$RunnerArgs)
    if ($Only -ne "" -and $Only -ne $Tag) { return }
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $outFile = Join-Path $b "verify_v28_$Tag.out"
    & powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_v28.ps1") @RunnerArgs 2>&1 |
        Tee-Object -FilePath $outFile | Out-Host
    $sw.Stop()
    $dir = Join-Path $sym "v28_$Tag"
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    Get-ChildItem $b -File -Filter "*v28*$Tag*" -ErrorAction SilentlyContinue |
        Copy-Item -Destination $dir -Force
    if (Test-Path $outFile) { Copy-Item $outFile $dir -Force }
    "=== {0} ({1}): wall {2:N1}s" -f $Name, $Tag, $sw.Elapsed.TotalSeconds |
        Tee-Object -FilePath (Join-Path $dir "WALL.txt") -Append
}

if ($Rigs) {
    # 1) OVMF 2 CPU /init (Linux lifeboat, xAPIC profile).
    RunRig "OVMF 2CPU /init" "v28ovmf" @("-Mode","Ovmf","-Tag","v28ovmf","-Lb","lb_v28.bin",
        "-Efi","Sse42HvDxe_v28lin.efi","-StopMarker","Run /init","-Seconds","360")

    # 2) Clover 2 CPU /init (Linux lifeboat, xAPIC profile).
    RunRig "Clover 2CPU /init" "v28clover" @("-Mode","Clover","-Tag","v28clover","-Lb","lb_v28.bin",
        "-Efi","Sse42HvDxe_v28lin.efi","-StopMarker","Run /init","-Seconds","360")

    # 3) Clover 1 CPU S3 (legacy wake chain): the park/wake paths changed here.
    RunRig "Clover 1CPU S3" "v28s3c1" @("-Mode","Clover","-Tag","v28s3c1","-Config","bc_v28_clover1.txt",
        "-Master","clover_n_s3_master.img","-Lb","lb_v28s3.bin","-Efi","Sse42HvDxe_v28lin.efi",
        "-StopMarker","S3INIT: WAKE-OK,Kernel panic,S3INIT: FAIL","-Seconds","360")

    # 4) OVMF 2 CPU /init with ForceX2ApicPlatform=TRUE + LinuxDropIoApic=TRUE.
    RunRig "OVMF 2CPU /init x2APIC profile" "v28x2" @("-Mode","Ovmf","-Tag","v28x2",
        "-Lb","lb_v28x2.bin","-Efi","Sse42HvDxe_v28x2apic.efi",
        "-StopMarker","Run /init","-Seconds","360")
}
