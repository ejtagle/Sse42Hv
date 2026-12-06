# Sequentially verify every v18-audit commit on both rigs.
#
# For each commit: build RELEASE from the linked worktree, run the OVMF rig
# (absolute gate) and the Clover rig, then print one compact result line from
# each summary.  Stops before the next commit if the OVMF gate is not green -
# a regression introduced by commit N would otherwise be attributed to N+1.
param(
  [string]$Repo = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\work\Sse42HvDxe-v18",
  [switch]$OnlyFirst
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"

# Ordered by the audit's priority: HV1, MV2, MV1+MV3, MV4+MV5, R1-R5/R6, MV6.
$commits = @(


  @{ Sha = "5f9f2eb"; Tag = "mv13" },
  @{ Sha = "a77830a"; Tag = "mv45" },
  @{ Sha = "444e3c2"; Tag = "pcmpx" },
  @{ Sha = "24ae3bf"; Tag = "mv6"  }
)
if ($OnlyFirst) { $commits = @($commits[0]) }

$results = @()
foreach ($c in $commits) {
  Push-Location $Repo
  git checkout -q $c.Sha 2>&1 | Out-Null
  $sha = (git rev-parse --short HEAD)
  Pop-Location
  Write-Host ("=== {0} ({1}) ===" -f $c.Tag, $sha)

  & powershell -ExecutionPolicy Bypass -File (Join-Path $b "v18_build.ps1") -Tag $c.Tag -Repo $Repo | Out-Null
  if (-not (Test-Path (Join-Path $b "lb_$($c.Tag).bin"))) {
    Write-Host "BUILD FAILED for $($c.Tag) - stopping"
    break
  }

  $sw = [Diagnostics.Stopwatch]::StartNew()
  & powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_v18.ps1") -Mode Ovmf -Tag $c.Tag -Lb "lb_$($c.Tag).bin" | Out-Null
  $ovmfWall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
  $sw.Restart()
  & powershell -ExecutionPolicy Bypass -File (Join-Path $b "run_v18.ps1") -Mode Clover -Tag $c.Tag -Lb "lb_$($c.Tag).bin" | Out-Null
  $cloverWall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)

  function Field([string]$file, [string]$key) {
    if (-not (Test-Path $file)) { return "?" }
    $m = Select-String -Path $file -Pattern ("^" + [regex]::Escape($key) + "\s+(.*)$")
    if (-not $m) { return "?" }
    return $m[-1].Matches[0].Groups[1].Value.Trim()
  }
  $os = Join-Path $b "run_v18_Ovmf_$($c.Tag).summary.txt"
  $cs = Join-Path $b "run_v18_Clover_$($c.Tag).summary.txt"
  $line = [ordered]@{
    commit        = $sha
    tag           = $c.Tag
    ovmfInit      = Field $os "com1 Run /init"
    ovmfKatPass   = Field $os "com2 KAT PASS"
    ovmfKatFail   = Field $os "com2 KAT FAIL"
    ovmfX2apic    = Field $os "com1 x2apic enabled"
    ovmfPhysX2    = Field $os "com1 physical x2apic"
    ovmfS3Armed   = Field $os "com2 S3 ARMED"
    ovmfType9     = Field $os "com2 2 type-9"
    ovmfVmentry   = Field $os "com2 VM-entry fail"
    ovmfReset     = Field $os "com2 reset request"
    ovmfPanic     = Field $os "com1 panic"
    ovmfWall      = $ovmfWall
    cloverInit    = Field $cs "com1 Run /init"
    cloverKatPass = Field $cs "com2 KAT PASS"
    cloverKatFail = Field $cs "com2 KAT FAIL"
    cloverCr0     = Field $cs "log check_CR0"
    cloverGate    = Field $cs "log gate invalid"
    cloverReset   = Field $cs "com2 reset request"
    cloverPanic   = Field $cs "com1 panic"
    cloverWall    = $cloverWall
  }
  $results += [pscustomobject]$line
  $line.GetEnumerator() | ForEach-Object { "  {0,-14} {1}" -f $_.Key, $_.Value }

  if (($line.ovmfInit -ne "1") -or ($line.ovmfKatFail -ne "0")) {
    Write-Host "OVMF GATE FAILED for $($c.Tag) - stopping before the next commit"
    break
  }
}

Push-Location $Repo
git checkout -q v18-fixes 2>&1 | Out-Null
Pop-Location

$out = Join-Path $b "run_v18_ALL.summary.txt"
$results | Format-List | Out-String | Set-Content -Encoding utf8 $out
Write-Host ("summary: " + $out)
