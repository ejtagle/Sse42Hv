# PRIVATE verification driver for the v28 three-branch merge.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\merge_verify.ps1 -Tag m1 -Phase all
#   ... -Phase build | prod | s3
#
# Uses the private Sse42HvMerge package (bochstest\merge_build.ps1) with the
# COMMITTED DEFAULTS (ForceX2Apic=FALSE, LinuxDropIoApic=FALSE) for the two
# production rigs and the 1-CPU S3 rig.  Containers and EFI are private to the
# tag; every capture is copied out of volatile bochstest\ into
# symbols\kd\<tag>\ immediately after its run, and every log has wall time +
# exit code beside it (run_p.ps1 meta).
param(
  [ValidateSet("all", "build", "prod", "s3")][string]$Phase = "all",
  [string]$Tag = "m1",
  [string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe"
)

$ErrorActionPreference = "Stop"
$root  = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b     = Join-Path $root "bochstest"
$tools = Join-Path $root "tools"
$sym   = Join-Path $root "symbols\kd"

function Assert-NoRig([string]$Why) {
  $busy = @(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'" -ErrorAction SilentlyContinue)
  if ($busy.Count -gt 0) {
    $busy | ForEach-Object { Write-Host ("BUSY bochs pid={0} cmd={1}" -f $_.ProcessId, $_.CommandLine) }
    throw "refusing to $Why while a rig is running (another agent owns it?)"
  }
}

function Build-All {
  Write-Host ("=== build production EFI (committed defaults) tag={0}prod ===" -f $Tag)
  & powershell -ExecutionPolicy Bypass -File (Join-Path $b "merge_build.ps1") -Tag "${Tag}prod" `
      -LinuxDropIoApic off -ForceX2Apic off -Repo $Repo
  if ($LASTEXITCODE -ne 0) { throw "production build failed" }

  $kern = Join-Path $root "tmp\lifeboat_kernel.efi"
  $s3in = Join-Path $root "tmp\n_initrd.gz"
  if (-not (Test-Path $kern) -or -not (Test-Path $s3in)) { throw "missing $kern or $s3in" }
  $efi = Join-Path $b "Sse42HvDxe_${Tag}prod.efi"
  $lb  = Join-Path $b "lb_$Tag.bin"
  $lbs = Join-Path $b "lb_${Tag}s3.bin"
  & python (Join-Path $tools "mk_container.py") $lb --hv $efi --kernel $kern
  if ($LASTEXITCODE -ne 0) { throw "container build failed" }
  & python (Join-Path $tools "mk_container.py") $lbs --hv $efi --kernel $kern --initrd $s3in
  if ($LASTEXITCODE -ne 0) { throw "S3 container build failed" }
  foreach ($p in @($efi, $lb, $lbs)) {
    Write-Host ("artifact {0}  {1:N0} B  sha256={2}" -f $p, (Get-Item $p).Length,
                (Get-FileHash $p -Algorithm SHA256).Hash)
  }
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
  Write-Host ("captures preserved in {0}" -f $dst)
}

function Hash([string]$p) { (Get-FileHash $p -Algorithm SHA256).Hash }

function Run-One([string]$mode, [string]$tag, [string]$lb, [string]$efi, [string]$config, [string]$master, [string]$stop) {
  Assert-NoRig "run the $mode rig"
  $lbP  = Join-Path $b $lb
  $efiP = Join-Path $b $efi
  $preLb  = Hash $lbP
  $preEfi = Hash $efiP
  Write-Host ("=== {0} rig tag={1} ===" -f $mode, $tag)
  Write-Host ("pre-run lb={0} sha256={1}" -f $lb, $preLb)
  Write-Host ("pre-run efi={0} sha256={1}" -f $efi, $preEfi)
  $runArgs = @("-ExecutionPolicy","Bypass","-File",(Join-Path $b "run_p.ps1"),
               "-Mode",$mode,"-Tag",$tag,"-Seconds","300","-Lb",$lb,"-Efi",$efi)
  if ($config -ne "") { $runArgs += @("-Config",$config) }
  if ($master -ne "") { $runArgs += @("-Master",$master) }
  if ($stop -ne "")   { $runArgs += @("-StopMarker",$stop) }
  & powershell @runArgs
  Preserve $tag
  $meta = Join-Path $b "run_p_${mode}_$tag.meta.txt"
  if (-not (Test-Path $meta)) { throw "no meta for $tag" }
  $m = Get-Content $meta | ConvertFrom-StringData
  if ($m.lb_sha256 -ne $preLb -or $m.efi_sha256 -ne $preEfi) {
    throw ("HASH CHANGED DURING RUN $tag : lb {0}->{1} efi {2}->{3}" -f $preLb, $m.lb_sha256, $preEfi, $m.efi_sha256)
  }
  Write-Host ("meta: wall={0}s exit='{1}' budgetState={2} hit='{3}' lb_sha={4} efi_sha={5}" -f `
    $m.wall_s, $m.exit, $m.budgetState, $m.hit, $m.lb_sha256, $m.efi_sha256)
}

function Run-Prod {
  $lb = "lb_$Tag.bin"
  $efi = "Sse42HvDxe_${Tag}prod.efi"
  if (-not (Test-Path (Join-Path $b $lb)) -or -not (Test-Path (Join-Path $b $efi))) { throw "run build first" }
  Run-One "Ovmf" "${Tag}ovmf" $lb $efi "" "" "Run /init"
  Run-One "Clover" "${Tag}clover" $lb $efi "" "" "Run /init"
}

function Run-S3 {
  $lb = "lb_${Tag}s3.bin"
  $efi = "Sse42HvDxe_${Tag}prod.efi"
  if (-not (Test-Path (Join-Path $b $lb))) { throw "run build first" }
  Run-One "Clover" "${Tag}s3c1" $lb $efi "bc_p_clover1.txt" "clover_n_s3_master.img" `
      "S3INIT: WAKE-OK,Kernel panic,S3INIT: FAIL"
}

function C([string]$p, [string]$pat) {
  if (Test-Path $p) { @(Select-String -Path $p -Pattern $pat -SimpleMatch -ErrorAction SilentlyContinue).Count } else { 0 }
}

function Report {
  foreach ($pair in @(
      @("Ovmf",  "${Tag}ovmf",   (Join-Path $b "com1_p_Ovmf_${Tag}ovmf.out"),   (Join-Path $b "com2_p_Ovmf_${Tag}ovmf.out"),   (Join-Path $b "bochs_p_Ovmf_${Tag}ovmf.log")),
      @("Clover","${Tag}clover", (Join-Path $b "com1_p_Clover_${Tag}clover.out"),(Join-Path $b "com2_p_Clover_${Tag}clover.out"),(Join-Path $b "bochs_p_Clover_${Tag}clover.log")),
      @("Clover1","${Tag}s3c1",  (Join-Path $b "com1_p_Clover_${Tag}s3c1.out"), (Join-Path $b "com2_p_Clover_${Tag}s3c1.out"), (Join-Path $b "bochs_p_Clover_${Tag}s3c1.log")))) {
    $mode = $pair[0]; $com1 = $pair[2]; $com2 = $pair[3]; $log = $pair[4]
    if (-not (Test-Path $com1)) { continue }
    Write-Host ("--- {0} rig ({1}) ---" -f $mode, $pair[1])
    Write-Host ("com1 /init={0} WAKE-OK={1} panic={2} brought-up={3} CPU1-failed={4} x2apic-guest={5}" -f `
      (C $com1 "Run /init"), (C $com1 "S3INIT: WAKE-OK"), (C $com1 "Kernel panic"), (C $com1 "smp: Brought up"),
      (C $com1 "CPU1 failed to report alive"), (C $com1 "switching to x2apic ops"))
    Write-Host ("com2 KAT PASS={0} FAIL={1} x2apic-ok={2} S3-ARMED={3} VM-entry-fail={4} triple-fault={5} FATAL={6} resets={7}" -f `
      (C $com2 "KAT] PASS"), (C $com2 "KAT] FAIL"), (C $com2 "x2APIC self-test OK"), (C $com2 "S3 ARMED"),
      (C $com2 "VM-entry failure:"), (C $com2 "GUEST TRIPLE FAULT"), (C $com2 "FATAL-HALT"), (C $log "resetting"))
    Write-Host ("log check_CR0={0} gate-flood={1} resetting={2}" -f `
      (C $log "check_CR0"), (C $log "gate descriptor is not valid"), (C $log "resetting"))
    $m = Select-String -Path $com1 -Pattern 'smp: Brought up' -ErrorAction SilentlyContinue | Select-Object -Last 1
    if ($m) { Write-Host ("brought-up line: " + $m.Line.Trim()) }
    if (Test-Path $com2) {
      $k = Select-String -Path $com2 -Pattern '\[KAT\] === Summary:' | Select-Object -Last 1
      if ($k) { Write-Host ("KAT summary: " + $k.Line.Trim()) }
    }
  }
}

switch ($Phase) {
  "build" { Build-All }
  "prod"  { Run-Prod; Report }
  "s3"    { Run-S3; Report }
  "all"   { Build-All; Run-Prod; Run-S3; Report }
}
exit 0
