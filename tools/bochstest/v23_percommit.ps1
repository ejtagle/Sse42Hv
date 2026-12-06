# Per-commit production-rig verification for the v23 audit fixes.
#
# For every commit on v23-fixes (oldest first): check it out in the linked
# worktree, build the Linux-rig EFI in the private Sse42HvV23 package, wrap it
# in a private container, and run the two production rigs (OVMF 2-CPU, Clover
# 2-CPU, stop at "Run /init").  Results are appended to
# tmp\v23_percommit_results.txt.  The production (LinuxDropIoApic=FALSE) build
# is verified once at the branch tip separately.
param(
  [string]$Prefix = "pc",
  [string[]]$Commits = @("efe6372","617a33c","a65f281","c9c3076","78d081d","613dc11","bb51bd1")
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
$repo = Join-Path $root "work\Sse42HvDxe-v23"
$out  = Join-Path $root "tmp\v23_percommit_results.txt"
$kern = Join-Path $root "tmp\lifeboat_kernel.efi"

function C([string]$p, [string]$pat) { if (Test-Path $p) { @(Select-String -Path $p -Pattern $pat -SimpleMatch).Count } else { -1 } }

"=== per-commit verification start $(Get-Date -Format s) ===" | Set-Content $out
foreach ($c in $Commits) {
  Write-Host "########## $c ##########"
  & git -C $repo checkout -q $c
  if ($LASTEXITCODE -ne 0) { throw "checkout $c failed" }

  $tag = "$Prefix$c"
  & powershell -ExecutionPolicy Bypass -File (Join-Path $b "v23_build.ps1") -Tag $tag -LinuxDropIoApic on | Out-Host
  if ($LASTEXITCODE -ne 0) { "COMMIT $c BUILD FAILED" | Add-Content $out; continue }
  $efi = "Sse42HvDxe_$tag.efi"
  $lb  = "lb_$tag.bin"
  & python (Join-Path $root "tools\mk_container.py") (Join-Path $b $lb) --hv (Join-Path $b $efi) --kernel $kern | Out-Null
  if ($LASTEXITCODE -ne 0) { "COMMIT $c CONTAINER FAILED" | Add-Content $out; continue }

  $busy = @(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'")
  if ($busy.Count -gt 0) { throw "a rig is running before $c" }

  $efiSha = (Get-FileHash (Join-Path $b $efi) -Algorithm SHA256).Hash
  $lbSha  = (Get-FileHash (Join-Path $b $lb) -Algorithm SHA256).Hash

  & powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_p.ps1") -Mode Ovmf -Tag $tag -Seconds 300 -Lb $lb -Efi $efi | Out-Null
  & powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_p.ps1") -Mode Clover -Tag $tag -Seconds 300 -Lb $lb -Efi $efi | Out-Null

  # Evaluate the tagged evidence of THIS commit.
  $o1 = Join-Path $b "com1_p_Ovmf_$tag.out";   $o2 = Join-Path $b "com2_p_Ovmf_$tag.out";   $ol = Join-Path $b "bochs_p_Ovmf_$tag.log"
  $c1 = Join-Path $b "com1_p_Clover_$tag.out"; $c2 = Join-Path $b "com2_p_Clover_$tag.out"; $cl = Join-Path $b "bochs_p_Clover_$tag.log"
  $line = "COMMIT $c  efi=$efiSha  lb=$lbSha  OVMF[/init={0} KATpass={1} KATfail={2} vmefail={3} resets={4} cr0={5}]  Clover[/init={6} KATpass={7} KATfail={8} vmefail={9} resets={10} cr0={11} gate={12}]" -f `
    (C $o1 "Run /init"), (C $o2 "KAT] PASS"), (C $o2 "KAT] FAIL"), (C $o2 "VM-entry failure:"), (C $ol "resetting"), (C $ol "check_CR0"), `
    (C $c1 "Run /init"), (C $c2 "KAT] PASS"), (C $c2 "KAT] FAIL"), (C $c2 "VM-entry failure:"), (C $cl "resetting"), (C $cl "check_CR0"), (C $cl "gate descriptor is not valid")
  $line | Tee-Object -FilePath $out -Append
  Write-Host $line
}

& git -C $repo checkout -q v23-fixes
"=== per-commit verification end $(Get-Date -Format s) ===" | Add-Content $out
