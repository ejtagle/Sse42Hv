# JOB 1 rig matrix on the v32+v33 merge tree (work\Sse42HvDxe-m2).
#
#   powershell -ExecutionPolicy Bypass -File tools\m2_rigs.ps1
#
# Three required greens: OVMF 2-CPU /init, Clover 2-CPU /init, Clover 1-CPU S3
# (S3INIT: WAKE-OK).  Plus the x2APIC profile (second phase, -X2 switch).
#
# Serial: every run is its own *_m2_<tag>* copy of the config, disk and COM
# files, and the runner refuses to start while another bochs runs, so a
# concurrent agent's rig cannot race this one.  Verdicts come from GUEST
# markers only - never from wall time.
param([switch]$X2, [switch]$SkipFirstThree)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
$log  = Join-Path $root "tmp\m2_rigs.log"
if (-not $SkipFirstThree) { "START $(Get-Date -Format o)" | Set-Content $log }

$results = @()

function Run-Rig {
    param([string]$Name, [string]$Tag, [string[]]$RigArgs, [string]$Com1, [string]$Com2,
          [string[]]$Must, [string[]]$MustNot)
    $sw = [Diagnostics.Stopwatch]::StartNew()
    & powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_m2.ps1") @RigArgs 2>&1 | Out-Host
    $rc = $LASTEXITCODE
    $sw.Stop()
    $verdict = "GREEN"
    $notes = @()
    foreach ($m in $Must) {
        $f = if ($m -match '^com2:') { $Com2 } else { $Com1 }
        $p = if ($m -match '^com2:') { $m.Substring(5) } else { $m }
        $n = if (Test-Path $f) { @(Select-String -Path $f -Pattern $p -SimpleMatch -ErrorAction SilentlyContinue).Count } else { 0 }
        if ($n -eq 0) { $verdict = "RED"; $notes += "missing:$p" }
    }
    foreach ($m in $MustNot) {
        $f = if ($m -match '^com2:') { $Com2 } else { $Com1 }
        $p = if ($m -match '^com2:') { $m.Substring(5) } else { $m }
        $n = if (Test-Path $f) { @(Select-String -Path $f -Pattern $p -SimpleMatch -ErrorAction SilentlyContinue).Count } else { 0 }
        if ($n -gt 0) { $verdict = "RED"; $notes += "forbidden:$p" }
    }
    $k = if (Test-Path $Com2) { @(Select-String -Path $Com2 -Pattern '\[KAT\] === Summary' -ErrorAction SilentlyContinue) } else { @() }
    $kat = if ($k.Count -gt 0) { ($k[-1].Line -replace '.*Summary:\s*', '') } else { "none" }
    $line = ("=== {0,-26} tag={1,-14} wall={2,7:N1}s rc={3} {4} KAT={5} {6}" -f `
        $Name, $Tag, $sw.Elapsed.TotalSeconds, $rc, $verdict, $kat, ($notes -join ' '))
    $line | Add-Content $log
    Write-Output $line
    $script:results += $line
    return $verdict
}

if (-not $SkipFirstThree) {
    Run-Rig "OVMF 2CPU /init" "m2ovmf" @(
        "-Mode","Ovmf","-Tag","m2ovmf","-Lb","lb_m2_lin.bin","-Efi","Sse42HvDxe_m2lin.efi",
        "-StopMarker","Run /init,Kernel panic","-Seconds","360") `
        (Join-Path $b "com1_m2_m2ovmf.out") (Join-Path $b "com2_m2_m2ovmf.out") `
        @("Run /init") @("Kernel panic")

    Run-Rig "Clover 2CPU /init" "m2clover" @(
        "-Mode","Clover","-Tag","m2clover","-BaseConfig","bc_v28_clover.txt",
        "-Master","clover_x_master.img","-Lb","lb_m2_lin.bin","-Efi","Sse42HvDxe_m2lin.efi",
        "-StopMarker","Run /init,Kernel panic","-Seconds","360") `
        (Join-Path $b "com1_m2_m2clover.out") (Join-Path $b "com2_m2_m2clover.out") `
        @("Run /init") @("Kernel panic")

    Run-Rig "Clover 1CPU S3" "m2s3" @(
        "-Mode","Clover","-Tag","m2s3","-BaseConfig","bc_v28_clover1.txt",
        "-Master","clover_n_s3_master.img","-Lb","lb_m2_s3.bin","-Efi","Sse42HvDxe_m2lin.efi",
        "-StopMarker","S3INIT: WAKE-OK,S3INIT: FAIL,Kernel panic","-Seconds","420") `
        (Join-Path $b "com1_m2_m2s3.out") (Join-Path $b "com2_m2_m2s3.out") `
        @("S3INIT: WAKE-OK") @("S3INIT: FAIL","Kernel panic")
}

if ($X2) {
    Run-Rig "OVMF 2CPU x2APIC" "m2x2" @(
        "-Mode","Ovmf","-Tag","m2x2","-BaseConfig","bc_v28_ovmf.txt",
        "-Lb","lb_m2_x2.bin","-Efi","Sse42HvDxe_m2x2.efi",
        "-StopMarker","Run /init,Kernel panic","-Seconds","360") `
        (Join-Path $b "com1_m2_m2x2.out") (Join-Path $b "com2_m2_m2x2.out") `
        @("Run /init") @("Kernel panic")
}

"DONE $(Get-Date -Format o)" | Add-Content $log
Write-Output "M2_RIGS_DONE"
