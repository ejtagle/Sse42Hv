# PRIVATE verification chain for the S3-cluster work.
#
# Runs the remaining rigs and the remaining test builds SEQUENTIALLY (a rig is
# never allowed to share the host with a build; that produced false hangs
# before).  Every step appends a line to bochstest\rr_chain.log and its own
# wall/exit/budget summary is written by run_rm.ps1 / run_p.ps1.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\rr_chain.ps1
param(
  [ValidateSet("all", "pi", "x2apic", "s3", "prod")][string]$Only = "all"
)

$ErrorActionPreference = "Continue"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
$log  = Join-Path $b "rr_chain.log"

function Note([string]$s) {
  $line = "{0}  {1}" -f (Get-Date -Format "HH:mm:ss"), $s
  Add-Content -Path $log -Value $line
  Write-Output $line
}

function Have([string]$f) { Test-Path (Join-Path $b $f) }

# --- 1) OVMF PI S3 cycle (test-trigger build) -------------------------------
if (($Only -eq "all" -or $Only -eq "pi") -and (Have "lb_pi.bin")) {
  Note "PI run: start"
  & powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_p.ps1") `
      -Mode Ovmf -Tag pi -Lb lb_pi.bin -Efi Sse42HvDxe_pi.efi `
      -StopMarker "Install PPI: 88C9D306,Kernel panic" -Seconds 200 | Out-Null
  Note ("PI run: " + ((Get-Content (Join-Path $b "run_p_Ovmf_pi.out") -Raw) -replace "\s+$", ""))
}

# --- 2) x2APIC-only platform build + Clover run -----------------------------
if ($Only -eq "all" -or $Only -eq "x2apic") {
  Note "x2apic build: start"
  & powershell -ExecutionPolicy Bypass -File (Join-Path $b "rr_build.ps1") -Tag x2 -Test x2apic |
      ForEach-Object { Note ("x2apic build: " + $_) }
  if (Have "lb_x2.bin") {
    Note "x2apic run: start"
    & powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_rm.ps1") `
        -Mode Clover -Tag x2 -Lb lb_x2.bin -Seconds 260 | Out-Null
    Note ("x2apic run: " + ((Get-Content (Join-Path $b "run_rm_Clover_x2.summary.txt") -Raw) -replace "\s+$", ""))
  }
}

# --- 3) production build (final artifact) -----------------------------------
if ($Only -eq "all" -or $Only -eq "s3" -or $Only -eq "prod") {
  Note "prod build: start"
  & powershell -ExecutionPolicy Bypass -File (Join-Path $b "rr_build.ps1") -Tag rr2 -Test default |
      ForEach-Object { Note ("prod build: " + $_) }
}

# --- 4) Clover S3 cycle (guest-initiated) -----------------------------------
if (($Only -eq "all" -or $Only -eq "s3") -and (Have "Sse42HvDxe_rr2.efi")) {
  Note "s3 container: start"
  & powershell -ExecutionPolicy Bypass -File (Join-Path $b "rr_build.ps1") -Tag s3 -Initrd s3 `
      -Test default -SkipBuild -EfiTag rr2 | ForEach-Object { Note ("s3 container: " + $_) }
  if (Have "lb_s3.bin") {
    Note "s3 run: start"
    & powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_p.ps1") `
        -Mode Clover -Tag s3 -Lb lb_s3.bin -Efi Sse42HvDxe_rr2.efi `
        -Master clover_n_s3_master.img `
        -StopMarker "S3INIT: WAKE-OK,S3INIT: FAIL,Kernel panic" -Seconds 240 | Out-Null
    Note ("s3 run: " + ((Get-Content (Join-Path $b "run_p_Clover_s3.out") -Raw) -replace "\s+$", ""))
  }
}

# --- 5) production baselines: OVMF then Clover ------------------------------
if (($Only -eq "all" -or $Only -eq "prod") -and (Have "lb_rr2.bin")) {
  Note "OVMF prod run: start"
  & powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_rm.ps1") `
      -Mode Ovmf -Tag rr2 -Lb lb_rr2.bin -Seconds 240 | Out-Null
  Note ("OVMF prod run: " + ((Get-Content (Join-Path $b "run_rm_Ovmf_rr2.summary.txt") -Raw) -replace "\s+$", ""))

  Note "Clover prod run: start"
  & powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_rm.ps1") `
      -Mode Clover -Tag rr2 -Lb lb_rr2.bin -Seconds 260 | Out-Null
  Note ("Clover prod run: " + ((Get-Content (Join-Path $b "run_rm_Clover_rr2.summary.txt") -Raw) -replace "\s+$", ""))
}

Note "chain: done"
