# Confirm the known-red 2-CPU S3 regression is NOT made worse by the merge.
#
#   powershell -ExecutionPolicy Bypass -File tools\m2_s3_2cpu.ps1
#
# The regression is cf7a3da: with the multi-vCPU S3 arm and two vCPUs, the
# wake chain reports S3INIT: WAKE-OK on CPU0 but CPU1 never reports alive
# ("CPU1 failed to report alive state") and CPU1 triple-faults at rip=0xFF65.
# This is a KNOWN-RED that the merge is not expected to fix; the check is that
# the signature is unchanged (and not replaced by something new).
$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
$log  = Join-Path $root "tmp\m2_s3_2cpu.log"
"START $(Get-Date -Format o)" | Set-Content $log

# 1) build the s3test profile (it adds the rig-only S3 port channel; the arm
#    itself no longer needs a PCD - S3 is unconditional)
& powershell -ExecutionPolicy Bypass -File (Join-Path $root "tools\build_m2.ps1") -Profile s3test 2>&1 |
    Select-String -Pattern 'build rc=|compiler warnings|driver    :' | ForEach-Object { $_.Line } |
    Add-Content $log
$efi = Join-Path $b "Sse42HvDxe_m2s3test.efi"
if (-not (Test-Path $efi)) { "BUILD FAILED - no s3test driver" | Add-Content $log; exit 1 }

# 2) the loader container must carry this driver
python (Join-Path $root "tools\repack_container.py") (Join-Path $b "lb_v33_s3.bin") $efi (Join-Path $b "lb_m2_s3test.bin") |
    Select-Object -Last 1 | Add-Content $log

# 3) run it: 2 vCPUs (bc_v28_clover.txt) + the S3 master + the S3 container
$sw = [Diagnostics.Stopwatch]::StartNew()
& powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_m2.ps1") -Mode Clover -Tag "m2s3t2" `
    -BaseConfig "bc_v28_clover.txt" -Master "clover_n_s3_master.img" `
    -Lb "lb_m2_s3test.bin" -Efi "Sse42HvDxe_m2s3test.efi" `
    -StopMarker "S3INIT: WAKE-OK,S3INIT: FAIL,Kernel panic" -Seconds 420 2>&1 | Out-Host
$sw.Stop()

$c1 = Join-Path $b "com1_m2_m2s3t2.out"
$c2 = Join-Path $b "com2_m2_m2s3t2.out"
function Hits([string]$p, [string]$pat) {
    if (-not (Test-Path $p)) { return 0 }
    return @(Select-String -Path $p -Pattern $pat -SimpleMatch -ErrorAction SilentlyContinue).Count
}
$wake = Hits $c1 "S3INIT: WAKE-OK"
$up   = Hits $c1 "CPU1 is up"
$lost = Hits $c1 "CPU1 failed to report alive state"
$tri  = Hits $c2 "GUEST TRIPLE FAULT"
$arm  = Hits $c2 "SIPI/VM86: shadow paging ON"
$v    = if (($wake -gt 0) -and ($lost -eq 0) -and ($tri -eq 0)) { "GREEN" }
        elseif ($wake -gt 0) { "RED-CPU1-LOST" } else { "RED-NO-WAKE" }
$line = ("=== 2-CPU S3: wall {0:N1}s WAKE-OK={1} CPU1up={2} CPU1lost={3} triple={4} arm={5} VERDICT={6}" -f
         $sw.Elapsed.TotalSeconds, $wake, $up, $lost, $tri, $arm, $v)
$line | Add-Content $log
Write-Output $line
"DONE $(Get-Date -Format o)" | Add-Content $log
