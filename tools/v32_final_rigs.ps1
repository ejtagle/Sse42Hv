# Final v32 rig matrix on the rebased tree (47a7ba4 + v32 commits).
#   powershell -ExecutionPolicy Bypass -File tools\v32_final_rigs.ps1
# Serial: every run refuses to start while another bochs runs.
$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"

function Rig {
    param([string]$Name, [string]$Tag, [string[]]$RunnerArgs)
    $sw = [Diagnostics.Stopwatch]::StartNew()
    & powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_v32.ps1") @RunnerArgs 2>&1 | Out-Host
    $sw.Stop()
    ("=== {0}: wall {1:N1}s" -f $Name, $sw.Elapsed.TotalSeconds) | Add-Content (Join-Path $root "tmp\v32_final_rigs.log")
}

"START $(Get-Date -Format HH:mm:ss)" | Set-Content (Join-Path $root "tmp\v32_final_rigs.log")

Rig "OVMF 2CPU /init (final)" "finalovmf" @("-Mode","Ovmf","-Tag","finalovmf","-Lb","lb_v32_lin.bin",
    "-Efi","Sse42HvDxe_v32lin.efi","-StopMarker","Run /init,Kernel panic","-Seconds","360")

Rig "Clover 2CPU /init (final)" "finalclover" @("-Mode","Clover","-Tag","finalclover","-Lb","lb_v32_lin.bin",
    "-Efi","Sse42HvDxe_v32lin.efi","-StopMarker","Run /init,Kernel panic","-Seconds","360")

Rig "Clover 1CPU S3 (final)" "finals3" @("-Mode","Clover","-Tag","finals3","-BaseConfig","bc_v28_clover1.txt",
    "-Master","clover_n_s3_master.img","-Lb","lb_v32_s3.bin","-Efi","Sse42HvDxe_v32lin.efi",
    "-StopMarker","S3INIT: WAKE-OK,S3INIT: FAIL,Kernel panic","-Seconds","420")

# 2-CPU S3 experiment (TestArm=TRUE private build, bc_v28_clover.txt = 2 vCPUs).
# Judged from the guest COM1 log: after "S3INIT: writing" the good shape is
# "CPU1 is up" before WAKE-OK; the cf7a3da regression shows
# "CPU1 failed to report alive state" instead, plus a hypervisor triple fault
# at rip=0xFF65 on CPU1.
$sw = [Diagnostics.Stopwatch]::StartNew()
& powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_v32.ps1") -Mode Clover -Tag "s3t2cpu" `
    -BaseConfig "bc_v28_clover.txt" -Master "clover_n_s3_master.img" `
    -Lb "lb_v32_s3test.bin" -Efi "Sse42HvDxe_v32s3test.efi" `
    -StopMarker "S3INIT: WAKE-OK,S3INIT: FAIL,Kernel panic" -Seconds 420 2>&1 | Out-Host
$sw.Stop()
$c1 = Join-Path $b "com1_v32_s3t2cpu.out"
$c2 = Join-Path $b "com2_v32_s3t2cpu.out"
function Hits([string]$p, [string]$pat) {
    if (-not (Test-Path $p)) { return 0 }
    return @(Select-String -Path $p -Pattern $pat -SimpleMatch -ErrorAction SilentlyContinue).Count
}
$wake  = Hits $c1 "S3INIT: WAKE-OK"
$up    = Hits $c1 "CPU1 is up"
$lost  = Hits $c1 "CPU1 failed to report alive state"
$tri   = Hits $c2 "GUEST TRIPLE FAULT"
$arm   = Hits $c2 "SIPI/VM86: shadow paging ON"
$verdict = if (($wake -gt 0) -and ($lost -eq 0) -and ($tri -eq 0)) { "GREEN" } elseif ($wake -gt 0) { "RED-CPU1-LOST" } else { "RED-NO-WAKE" }
("=== 2-CPU S3: wall {0:N1}s WAKE-OK={1} CPU1up={2} CPU1lost={3} triple={4} arm={5} VERDICT={6}" -f
    $sw.Elapsed.TotalSeconds, $wake, $up, $lost, $tri, $arm, $verdict) |
    Add-Content (Join-Path $root "tmp\v32_final_rigs.log")

"DONE $(Get-Date -Format HH:mm:ss)" | Add-Content (Join-Path $root "tmp\v32_final_rigs.log")
Write-Output "FINAL_RIGS_DONE rc=$probeRc"
