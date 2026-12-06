# PRIVATE legacy-S3 rig runner (2-CPU and 1-CPU Clover) for the BSP<->AP
# deadlock investigation.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\s3run.ps1 -Mode Clover2 -Tag s3i1 -Lb lb_s3i1.bin -Seconds 300
#   powershell -ExecutionPolicy Bypass -File bochstest\s3run.ps1 -Mode Clover1 -Tag s3i1 -Lb lb_s3i1.bin -Seconds 260
#
# Unlike winfix_run.ps1 this does NOT stop at "Run /init": the S3 initrd runs
# /init, selects "deep" and writes "mem" to /sys/power/state, so the run must
# continue through the suspend/resume.  It stops early only on the documented
# success marker (S3INIT: WAKE-OK) or a kernel panic; otherwise it runs the
# whole budget and reports the stall window.
#
# Configs/disk/output names are private to this runner: bc_s3_<mode>.txt,
# clover_s3.img / clover_s3c1.img, com1_s3_<Mode>_<Tag>.out, ...
param(
  [Parameter(Mandatory = $true)][ValidateSet("Clover2", "Clover1")][string]$Mode,
  [string]$Tag = "s3",
  [string]$Lb = "",
  [int]$Seconds = 300
)
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
if ($Lb -eq "") { $Lb = "lb_$Tag.bin" }
if (-not (Test-Path (Join-Path $b $Lb))) { throw "missing $Lb" }
$efiPath = Join-Path $b "Sse42HvDxe_$Tag.efi"

$cfg   = Join-Path $b ("bc_s3_" + $Mode.ToLower() + ".txt")
$disk  = if ($Mode -eq "Clover2") { "clover_s3.img" } else { "clover_s3c1.img" }
$com1  = Join-Path $b "com1_s3_$($Mode).out"
$com2  = Join-Path $b "com2_s3_$($Mode).out"
$log   = Join-Path $b "bochs_s3_$($Mode).log"
$env:BX_LOADFILE = Join-Path $b $Lb

foreach ($f in @($com1, $com2, $log)) { Remove-Item $f -ErrorAction SilentlyContinue }
Copy-Item (Join-Path $b "clover_v18_master.img") (Join-Path $b $disk) -Force
Remove-Item ((Join-Path $b $disk) + ".lock") -ErrorAction SilentlyContinue

function Sz([string]$Path) { if (Test-Path $Path) { (Get-Item $Path).Length } else { 0 } }

$sw = [Diagnostics.Stopwatch]::StartNew()
$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = $bochs
$psi.Arguments = "-q -unlock -f `"$cfg`""
$psi.UseShellExecute = $false
$psi.CreateNoWindow = $true
$p = [System.Diagnostics.Process]::Start($psi)
$hit = ""
$timedOut = $false
while ($true) {
  $el = $sw.Elapsed.TotalSeconds
  if ($el -ge $Seconds -or $p.HasExited) { break }
  Start-Sleep -Milliseconds 1000
  if (Test-Path $com1) {
    $t = Get-Content $com1 -Raw -ErrorAction SilentlyContinue
    if ($t) {
      if ($t.Contains("S3INIT: WAKE-OK")) { $hit = "WAKE-OK"; break }
      if ($t.Contains("Kernel panic"))   { $hit = "panic"; break }
    }
  }
}
$wall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
if ($sw.Elapsed.TotalSeconds -ge $Seconds) { $timedOut = $true }
if (-not $p.HasExited) { try { $p.Kill() } catch {}; Start-Sleep -Milliseconds 800 }
$p.WaitForExit(5000) | Out-Null
$ec = if ($p.HasExited) { "" + $p.ExitCode } else { "killed-after-run" }
$budgetState = if ($timedOut -and $hit -eq "") { "EXHAUSTED-TIMEOUT" }
               elseif ($hit -ne "") { "marker-stop-within-budget" }
               else { "process-exited-early" }

foreach ($pair in @(@($com1, "com1_s3_$($Mode)_$Tag.out"), @($com2, "com2_s3_$($Mode)_$Tag.out"),
                    @($log, "bochs_s3_$($Mode)_$Tag.log"))) {
  if (Test-Path $pair[0]) { Copy-Item $pair[0] (Join-Path $b $pair[1]) -Force }
}

function Cnt([string]$Path, [string]$Pattern) {
  if (-not (Test-Path $Path)) { return 0 }
  return @(Select-String -Path $Path -Pattern $Pattern -SimpleMatch -ErrorAction SilentlyContinue).Count
}

$lines = @()
$lines += ("=== S3 {0} {1}: {2:N1}s wall (budget {3}s, {4}, exited={5}, exit {6}), hit='{7}', com1={8}B com2={9}B log={10}B" -f `
  $Mode, $Tag, $wall, $Seconds, $budgetState, $p.HasExited, $ec, $hit, (Sz $com1), (Sz $com2), (Sz $log))
$lines += ("lb={0} sha256={1}" -f $Lb, (Get-FileHash (Join-Path $b $Lb) -Algorithm SHA256).Hash)
$lines += if (Test-Path $efiPath) { ("driver {0} sha256={1}" -f (Split-Path $efiPath -Leaf), (Get-FileHash $efiPath -Algorithm SHA256).Hash) } else { "driver sha256=(none)" }

$rows = [ordered]@{
  "com1 WAKE-OK"            = @($com1, "S3INIT: WAKE-OK")
  "com1 S3INIT write"       = @($com1, "S3INIT: writing")
  "com1 Enabling CPUs"      = @($com1, "Enabling non-boot CPUs")
  "com1 Booting Node0 CPU1" = @($com1, "Booting Node 0 Processor 1")
  "com1 brought up 2"       = @($com1, "1 node, 2 CPUs")
  "com1 brought up"         = @($com1, "smp: Brought up")
  "com1 CPU1 failed"        = @($com1, "CPU1 failed to report alive")
  "com1 panic"              = @($com1, "Kernel panic")
  "com2 S3 ARMED"           = @($com2, "[Sse42Hv] S3 ARMED")
  "com2 S3 park:"           = @($com2, "[Sse42Hv] S3 park:")
  "com2 WAKE parked"        = @($com2, "AP(s) parked under the hypervisor")
  "com2 S3 WAKE stage3"     = @($com2, "S3 WAKE: stage 3")
  "com2 postwake exits"     = @($com2, "S3 postwake:")
  "com2 CPU0 ext vectors"   = @($com2, "S3 postwake: CPU0 external interrupt")
  "com2 0xfb"               = @($com2, "vector=0xfb")
  "com2 probe IPI"          = @($com2, "S3 probe IPI")
  "com2 KAT PASS"           = @($com2, "KAT] PASS")
  "com2 KAT FAIL"           = @($com2, "KAT] FAIL")
  "com2 VM-entry fail"      = @($com2, "VM-entry failure:")
  "com2 triple fault"       = @($com2, "GUEST TRIPLE FAULT")
  "com2 reset request"      = @($com2, "platform reset")
  "log check_CR0"           = @($log, "check_CR0")
  "log gate invalid"        = @($log, "gate descriptor is not valid")
  "log resetting"           = @($log, "resetting")
}
foreach ($k in $rows.Keys) { $lines += ("{0,-26} {1}" -f $k, (Cnt $rows[$k][0] $rows[$k][1])) }
if (Test-Path $com2) {
  $sm = Select-String -Path $com2 -Pattern "Summary: (\d+) passed, (\d+) failed" -ErrorAction SilentlyContinue
  if ($sm) { $lines += ("KAT total: {0} passed, {1} failed" -f $sm[-1].Matches[0].Groups[1].Value, $sm[-1].Matches[0].Groups[2].Value) }
}
if (Test-Path $com1) { $lines += ("[com1 tail] " + ((Get-Content $com1 | Select-Object -Last 1) -replace "`r", "")) }
if (Test-Path $com2) { $lines += ("[com2 tail] " + ((Get-Content $com2 | Select-Object -Last 1) -replace "`r", "")) }
$lines | Tee-Object -FilePath (Join-Path $b "run_s3_$($Mode)_$Tag.summary.txt") | Write-Output
exit 0
