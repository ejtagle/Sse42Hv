# Phase-2 decisive A/B on the FINAL merged tree:
#   OVMF 2-CPU Linux, ForceX2Apic=FALSE, toggling ONLY PcdSse42HvLinuxDropIoApic.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\ab_verify.ps1 -Phase build
#   powershell -ExecutionPolicy Bypass -File bochstest\ab_verify.ps1 -Phase run -Repeats 2
#   ... -Phase run -Repeats 2 -ExtraX2          (also build/run the x2APIC profile as
#                                                a diagnostic reference, not the A/B)
#
# Both arms are built from the same worktree/commit with the private
# Sse42HvMerge package; the ONLY DSC difference is PcdSse42HvLinuxDropIoApic
# (ForceX2Apic stays FALSE).  Each EFI is recorded with an explicit PCD record
# and both container/EFI sha256 are re-checked immediately before the run and
# compared with the run meta after it.  Runs alternate arms to spread any slow
# host drift; every capture is copied to symbols\kd\<tag>\.
param(
  [ValidateSet("build", "run", "all")][string]$Phase = "all",
  [string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe",
  [int]$Repeats = 2,
  [switch]$ExtraX2
)

$ErrorActionPreference = "Stop"
$root  = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b     = Join-Path $root "bochstest"
$tools = Join-Path $root "tools"
$sym   = Join-Path $root "symbols\kd"

function Assert-NoRig([string]$Why) {
  $busy = @(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'" -ErrorAction SilentlyContinue)
  if ($busy.Count -gt 0) {
    $busy | ForEach-Object { Write-Host ("BUSY bochs pid={0}" -f $_.ProcessId) }
    throw "refusing to $Why while a rig is running"
  }
}

function Hash([string]$p) { (Get-FileHash $p -Algorithm SHA256).Hash }

function Build-Arm([string]$tag, [string]$force, [string]$linux) {
  Write-Host ("=== build arm {0}: ForceX2Apic={1} LinuxDropIoApic={2} ===" -f $tag, $force, $linux)
  & powershell -ExecutionPolicy Bypass -File (Join-Path $b "merge_build.ps1") -Tag $tag `
      -ForceX2Apic $force -LinuxDropIoApic $linux -Repo $Repo
  if ($LASTEXITCODE -ne 0) { throw "build failed for $tag" }
}

function Build-Container([string]$tag) {
  $efi = Join-Path $b "Sse42HvDxe_$tag.efi"
  $lb  = Join-Path $b "lb_$tag.bin"
  $kern = Join-Path $root "tmp\lifeboat_kernel.efi"
  & python (Join-Path $tools "mk_container.py") $lb --hv $efi --kernel $kern
  if ($LASTEXITCODE -ne 0) { throw "container build failed for $tag" }
  Write-Host ("container {0}  {1:N0} B  sha256={2}" -f $lb, (Get-Item $lb).Length, (Hash $lb))
}

function Pcd([string]$tag, [string]$key) {
  $p = Join-Path $b "Sse42HvDxe_$tag.pcd.txt"
  if (-not (Test-Path $p)) { return "?" }
  $line = Select-String -Path $p -Pattern ("^" + [regex]::Escape($key) + "\s*=") | Select-Object -First 1
  if ($line) { ($line.Line -split '=', 2)[1].Trim() } else { "?" }
}

function Preserve([string]$tag) {
  $dst = Join-Path $sym $tag
  New-Item -ItemType Directory -Force -Path $dst | Out-Null
  foreach ($f in @("com1_p_*_$tag.out", "com2_p_*_$tag.out", "bochs_p_*_$tag.log",
                   "run_p_*_$tag.meta.txt", "run_p_*_$tag.out", "Sse42HvDxe_$tag.pcd.txt")) {
    Get-ChildItem (Join-Path $b $f) -ErrorAction SilentlyContinue | ForEach-Object {
      Copy-Item $_.FullName $dst -Force
    }
  }
}

$results = New-Object System.Collections.ArrayList

function Run-Arm([string]$arm, [string]$tag) {
  $lb  = "lb_ab$arm.bin"
  $efi = "Sse42HvDxe_ab$arm.efi"
  $lbP  = Join-Path $b $lb
  $efiP = Join-Path $b $efi
  Assert-NoRig "run $tag"
  $preLb  = Hash $lbP
  $preEfi = Hash $efiP
  Write-Host ("=== OVMF 2CPU arm={0} tag={1} ===" -f $arm, $tag)
  Write-Host ("pre-run efi={0} sha256={1}" -f $efi, $preEfi)
  Write-Host ("pre-run lb={0} sha256={1}" -f $lb, $preLb)
  & powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_p.ps1") -Mode Ovmf -Tag $tag `
      -Seconds 300 -Lb $lb -Efi $efi -StopMarker "Run /init"
  Preserve $tag
  $meta = Join-Path $b "run_p_Ovmf_$tag.meta.txt"
  $m = Get-Content $meta | ConvertFrom-StringData
  if ($m.lb_sha256 -ne $preLb -or $m.efi_sha256 -ne $preEfi) {
    throw "HASH CHANGED DURING RUN $tag"
  }
  $com1 = Join-Path $b "com1_p_Ovmf_$tag.out"
  $com2 = Join-Path $b "com2_p_Ovmf_$tag.out"
  $log  = Join-Path $b "bochs_p_Ovmf_$tag.log"
  function M([string]$p, [string]$pat, [string]$def) {
    if (-not (Test-Path $p)) { return $def }
    $x = Select-String -Path $p -Pattern $pat -ErrorAction SilentlyContinue | Select-Object -Last 1
    if ($x) { return $x.Line.Trim() } else { return $def }
  }
  function C([string]$p, [string]$pat) {
    if (Test-Path $p) { @(Select-String -Path $p -Pattern $pat -SimpleMatch -ErrorAction SilentlyContinue).Count } else { 0 }
  }
  $bring = M $com1 'smp: Brought up' 'none'
  $cpus = if ($bring -match '(\d+) CPU') { $matches[1] } else { '?' }
  $kat = M $com2 '\[KAT\] === Summary:' 'none'
  $prof = M $com2 'MADT rewritten' 'none'
  $res = [pscustomobject]@{
    arm = $arm; tag = $tag; package = (Pcd "ab$arm" 'package');
    ForceX2Apic = (Pcd "ab$arm" 'ForceX2Apic'); LinuxDropIoApic = (Pcd "ab$arm" 'LinuxDropIoApic');
    efi_sha256 = $m.efi_sha256; lb_sha256 = $m.lb_sha256;
    wall_s = $m.wall_s; exit = $m.exit; budgetState = $m.budgetState; hit = $m.hit;
    cpus = $cpus; brought_up = $bring;
    cpu1_failed = (C $com1 'CPU1 failed to report alive');
    x2apic_enabled = (C $com1 'x2apic: enabled by BIOS');
    madt_profile = $prof;
    kat = $kat;
    s3_armed = (C $com2 'S3 ARMED');
    vmefail = (C $com2 'VM-entry failure:');
    triple_fault = (C $com2 'GUEST TRIPLE FAULT');
    resets = (C $log 'resetting');
    check_cr0 = (C $log 'check_CR0');
    gate_flood = (C $log 'gate descriptor is not valid')
  }
  [void]$results.Add($res)
  Write-Host ("RESULT arm={0} run={1}: CPUs={2} x2apic_enabled={3} KAT='{4}' wall={5}s exit={6} efi_sha={7}" -f `
    $arm, $tag, $cpus, $res.x2apic_enabled, $kat, $m.wall_s, $m.exit, $m.efi_sha256)
}

switch ($Phase) {
  "build" {
    Build-Arm "aboff" "off" "off"
    Build-Arm "abon"  "off" "on"
    Build-Container "aboff"
    Build-Container "abon"
    if ($ExtraX2) {
      Build-Arm "abx2" "on" "on"
      Build-Container "abx2"
    }
  }
  "run" {
    for ($i = 1; $i -le $Repeats; $i++) {
      if (($i % 2) -eq 1) { Run-Arm "off" ("aboff{0}" -f $i); Run-Arm "on" ("abon{0}" -f $i) }
      else                { Run-Arm "on"  ("abon{0}"  -f $i); Run-Arm "off" ("aboff{0}" -f $i) }
    }
    if ($ExtraX2) {
      for ($i = 1; $i -le $Repeats; $i++) { Run-Arm "x2" ("abx2{0}" -f $i) }
    }
    $csv = Join-Path $b "ab_results.csv"
    $results | Export-Csv -NoTypeInformation -Path $csv
    Write-Host ""
    Write-Host "=== A/B summary (OVMF 2 CPU, ForceX2Apic=FALSE) ==="
    $results | Format-Table arm, tag, LinuxDropIoApic, cpus, x2apic_enabled, kat, s3_armed, vmefail, resets, wall_s -AutoSize | Out-String -Width 250 | Write-Host
    Write-Host ("results csv: {0}" -f $csv)
  }
  "all" {
    Build-Arm "aboff" "off" "off"
    Build-Arm "abon"  "off" "on"
    Build-Container "aboff"
    Build-Container "abon"
    if ($ExtraX2) { Build-Arm "abx2" "on" "on"; Build-Container "abx2" }
    for ($i = 1; $i -le $Repeats; $i++) {
      if (($i % 2) -eq 1) { Run-Arm "off" ("aboff{0}" -f $i); Run-Arm "on" ("abon{0}" -f $i) }
      else                { Run-Arm "on"  ("abon{0}"  -f $i); Run-Arm "off" ("aboff{0}" -f $i) }
    }
    if ($ExtraX2) { for ($i = 1; $i -le $Repeats; $i++) { Run-Arm "x2" ("abx2{0}" -f $i) } }
    $csv = Join-Path $b "ab_results.csv"
    $results | Export-Csv -NoTypeInformation -Path $csv
    Write-Host ""
    Write-Host "=== A/B summary (OVMF 2 CPU, ForceX2Apic=FALSE) ==="
    $results | Format-Table arm, tag, LinuxDropIoApic, cpus, x2apic_enabled, kat, s3_armed, vmefail, resets, wall_s -AutoSize | Out-String -Width 250 | Write-Host
    Write-Host ("results csv: {0}" -f $csv)
  }
}
exit 0
