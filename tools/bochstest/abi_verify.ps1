# PRIVATE verification driver for the abi audit fixes.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\abi_verify.ps1 -Phase build
#   powershell -ExecutionPolicy Bypass -File bochstest\abi_verify.ps1 -Phase prod
#   powershell -ExecutionPolicy Bypass -File bochstest\abi_verify.ps1 -Phase s3
#   powershell -ExecutionPolicy Bypass -File bochstest\abi_verify.ps1 -Phase all
#
# Every artifact is private to this driver: package Sse42HvAbi, EFI copies
# Sse42HvDxe_abiprod/abilin.efi, containers lb_abi.bin / lb_abis3.bin and the
# run_p.ps1 tags abiovmf / abiclover / abis3c1.  Captures are additionally
# copied out of volatile bochstest\ into symbols\kd\abi_<phase>\, because
# another agent's rig run can overwrite the live *_p* files.
#
# Phases:
#   build : production (LinuxDropIoApic=FALSE) + Linux rig (TRUE) EFI builds,
#           then the two Linux guest containers around tmp\lifeboat_kernel.efi.
#   prod  : OVMF 2-CPU and Clover 2-CPU normal boots (stop at "Run /init").
#   s3    : Clover 1-CPU S3 boot (WAKE-OK marker), the S3 regression guard.
#   all   : build + prod + s3.
param(
  [ValidateSet("all", "build", "prod", "s3")][string]$Phase = "all",
  [string]$Tag = "abi",
  [string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe-abifix"
)

$ErrorActionPreference = "Stop"
$root  = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b     = Join-Path $root "bochstest"
$edk   = Join-Path $root "edkenv\edk2"
$tools = Join-Path $root "tools"
$sym   = Join-Path $root "symbols\kd"

function Assert-NoRigOrBuild([string]$Why) {
  $busy = @(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'")
  if ($busy.Count -gt 0) {
    $busy | ForEach-Object { Write-Host ("BUSY bochs pid={0} cmd={1}" -f $_.ProcessId, $_.CommandLine) }
    throw "refusing to $Why while a rig is running (another agent owns it?)"
  }
}

function Build-All {
  Write-Host "=== build production (LinuxDropIoApic=FALSE) ==="
  & powershell -ExecutionPolicy Bypass -File (Join-Path $b "abi_build.ps1") -Tag "${Tag}prod" -LinuxDropIoApic off -Repo $Repo
  if ($LASTEXITCODE -ne 0) { throw "production build failed" }

  Write-Host "=== build Linux rig (LinuxDropIoApic=TRUE) ==="
  & powershell -ExecutionPolicy Bypass -File (Join-Path $b "abi_build.ps1") -Tag "${Tag}lin" -LinuxDropIoApic on -Repo $Repo
  if ($LASTEXITCODE -ne 0) { throw "Linux rig build failed" }

  $kern = Join-Path $root "tmp\lifeboat_kernel.efi"
  $s3in = Join-Path $root "tmp\n_initrd.gz"
  if (-not (Test-Path $kern) -or -not (Test-Path $s3in)) { throw "missing $kern or $s3in" }
  $efi = Join-Path $b "Sse42HvDxe_${Tag}lin.efi"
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
  $dst = Join-Path $sym "abi_$tag"
  New-Item -ItemType Directory -Force -Path $dst | Out-Null
  foreach ($f in @("com1_p_*_$tag.out", "com2_p_*_$tag.out", "bochs_p_*_$tag.log", "run_p_*_$tag.meta.txt")) {
    Get-ChildItem (Join-Path $b $f) -ErrorAction SilentlyContinue | ForEach-Object {
      Copy-Item $_.FullName $dst -Force
    }
  }
  Write-Host ("captures preserved in {0}" -f $dst)
}

function Run-Prod {
  Assert-NoRigOrBuild "run the production rigs"
  $lb = Join-Path $b "lb_$Tag.bin"
  $efi = Join-Path $b "Sse42HvDxe_${Tag}lin.efi"
  if (-not (Test-Path $lb) -or -not (Test-Path $efi)) { throw "run build first" }
  Write-Host ("pre-run lb  sha256={0}" -f (Get-FileHash $lb -Algorithm SHA256).Hash)
  Write-Host ("pre-run efi sha256={0}" -f (Get-FileHash $efi -Algorithm SHA256).Hash)
  Write-Host "=== OVMF 2-CPU production rig ==="
  & powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_p.ps1") -Mode Ovmf -Tag "${Tag}ovmf" `
      -Seconds 300 -Lb "lb_$Tag.bin" -Efi "Sse42HvDxe_${Tag}lin.efi"
  Preserve "${Tag}ovmf"
  Assert-NoRigOrBuild "run the Clover rig"
  Write-Host "=== Clover 2-CPU production rig ==="
  & powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_p.ps1") -Mode Clover -Tag "${Tag}clover" `
      -Seconds 300 -Lb "lb_$Tag.bin" -Efi "Sse42HvDxe_${Tag}lin.efi"
  Preserve "${Tag}clover"
}

function Run-S3 {
  Assert-NoRigOrBuild "run the 1-CPU S3 rig"
  $lb = Join-Path $b "lb_${Tag}s3.bin"
  $efi = Join-Path $b "Sse42HvDxe_${Tag}lin.efi"
  if (-not (Test-Path $lb)) { throw "run build first" }
  Write-Host ("pre-run lb  sha256={0}" -f (Get-FileHash $lb -Algorithm SHA256).Hash)
  Write-Host ("pre-run efi sha256={0}" -f (Get-FileHash $efi -Algorithm SHA256).Hash)
  Write-Host "=== Clover 1-CPU S3 rig (the WAKE-OK regression guard) ==="
  & powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_p.ps1") -Mode Clover -Tag "${Tag}s3c1" `
      -Seconds 300 -Lb "lb_${Tag}s3.bin" -Efi "Sse42HvDxe_${Tag}lin.efi" `
      -Config "bc_p_clover1.txt" -Master "clover_n_s3_master.img" `
      -StopMarker "S3INIT: WAKE-OK,Kernel panic,S3INIT: FAIL"
  Preserve "${Tag}s3c1"
}

function Report {
  foreach ($pair in @(
      @("Ovmf",  "${Tag}ovmf",   (Join-Path $b "com1_p_Ovmf_${Tag}ovmf.out"),   (Join-Path $b "com2_p_Ovmf_${Tag}ovmf.out"),   (Join-Path $b "bochs_p_Ovmf_${Tag}ovmf.log")),
      @("Clover","${Tag}clover", (Join-Path $b "com1_p_Clover_${Tag}clover.out"),(Join-Path $b "com2_p_Clover_${Tag}clover.out"),(Join-Path $b "bochs_p_Clover_${Tag}clover.log")),
      @("Clover1","${Tag}s3c1",  (Join-Path $b "com1_p_Clover_${Tag}s3c1.out"), (Join-Path $b "com2_p_Clover_${Tag}s3c1.out"), (Join-Path $b "bochs_p_Clover_${Tag}s3c1.log")))) {
    $mode = $pair[0]; $com1 = $pair[2]; $com2 = $pair[3]; $log = $pair[4]
    if (-not (Test-Path $com1)) { continue }
    function C([string]$p, [string]$pat) { if (Test-Path $p) { @(Select-String -Path $p -Pattern $pat -SimpleMatch -ErrorAction SilentlyContinue).Count } else { 0 } }
    Write-Host ("--- {0} rig ---" -f $mode)
    Write-Host ("com1 /init={0} WAKE-OK={1} panic={2} brought-up={3} x2apic-guest={4}" -f `
      (C $com1 "Run /init"), (C $com1 "S3INIT: WAKE-OK"), (C $com1 "Kernel panic"), (C $com1 "smp: Brought up"), (C $com1 "switching to x2apic ops"))
    Write-Host ("com2 KAT PASS={0} FAIL={1} x2apic-ok={2} S3-ARMED={3} VM-entry-fail={4} triple-fault={5} FATAL={6} resets={7}" -f `
      (C $com2 "KAT] PASS"), (C $com2 "KAT] FAIL"), (C $com2 "x2APIC self-test OK"), (C $com2 "S3 ARMED"),
      (C $com2 "VM-entry failure:"), (C $com2 "GUEST TRIPLE FAULT"), (C $com2 "FATAL-HALT"), (C $log "resetting"))
    Write-Host ("log check_CR0={0} gate-flood={1} resetting={2}" -f `
      (C $log "check_CR0"), (C $log "gate descriptor is not valid"), (C $log "resetting"))
    if (Test-Path $com2) {
      $m = Select-String -Path $com2 -Pattern '\[KAT\] === Summary:' | Select-Object -Last 1
      if ($m) { Write-Host ("KAT summary: " + $m.Line.Trim()) }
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
