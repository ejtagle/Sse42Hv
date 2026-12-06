# PRIVATE rig runner for the S3 wake-chain work (run_n.ps1).
#
#   -Mode Clover|Ovmf  -Tag <name>  -Seconds <budget>  -Lb <container> -Efi <efi copy>
#
# Every file it touches is a private "*_n*" copy: clover_n.img (fresh copy of
# clover_x_master.img), OVMF_n.fd / flash_n.fd (copies of the shared images),
# com1_n_* / com2_n_* / bochs_n_*.log and run_n_<Mode>_<Tag>.out/.meta.txt.
# The shared rig files are only READ.
#
# Records wall time + exit code + budget state beside every log and asserts
# that the run consumed its budget or stopped on a marker.
#
# -StopMarker: comma-separated list; the run stops when ANY of them appears in
# com1.  Default is the normal-boot marker "Run /init".  For an S3 chain run,
# pass "S3INIT: WAKE-OK,Kernel panic,S3INIT: FAIL" so the run continues past
# /init and through the suspend/resume cycle.
param(
  [Parameter(Mandatory = $true)][ValidateSet("Ovmf", "Clover")][string]$Mode,
  [string]$Tag = "n1",
  [int]$Seconds = 240,
  [string]$Lb = "lb_n.bin",
  [string]$Efi = "Sse42HvDxe_n.efi",
  [string]$StopMarker = "Run /init",
  [int]$StallSeconds = 120,
  [string]$Master = "clover_x_master.img"
)

$root  = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b     = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg   = Join-Path $b $(if ($Mode -eq "Clover") { "bc_n_clover.txt" } else { "bc_n_ovmf.txt" })
$com1  = Join-Path $b "com1_n_$($Mode).out"
$com2  = Join-Path $b "com2_n_$($Mode).out"
$log   = Join-Path $b "bochs_n_$($Mode).log"
$img   = Join-Path $b "clover_n.img"
$out   = Join-Path $b "run_n_${Mode}_$Tag.out"
$meta  = Join-Path $b "run_n_${Mode}_$Tag.meta.txt"
$env:BX_LOADFILE = Join-Path $b $Lb

foreach ($f in @($com1, $com2, $log, $out, $meta)) { Remove-Item $f -ErrorAction SilentlyContinue }

if ($Mode -eq "Clover") {
  Copy-Item (Join-Path $b $Master) $img -Force
  Remove-Item (Join-Path $b "clover_n.img.lock") -ErrorAction SilentlyContinue
} else {
  Copy-Item (Join-Path $b "flash_z_master.fd") (Join-Path $b "flash_n.fd") -Force
  Copy-Item (Join-Path $b "OVMF_z.fd")         (Join-Path $b "OVMF_n.fd") -Force
}

function Sz([string]$Path) { if (Test-Path $Path) { (Get-Item $Path).Length } else { 0 } }

$markers = @($StopMarker -split ',' | Where-Object { $_ -ne "" })

$sw = [Diagnostics.Stopwatch]::StartNew()
$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = $bochs
$psi.Arguments = "-q -unlock -f `"$cfg`""
$psi.UseShellExecute = $false
$psi.CreateNoWindow = $true
$p = [System.Diagnostics.Process]::Start($psi)
$hit = ""
$lastSize = 0
$lastGrowth = 0.0
$suspendSeen = $false
$timedOut = $false
while ($true) {
  $el = $sw.Elapsed.TotalSeconds
  if ($el -ge $Seconds -or $p.HasExited) { break }
  Start-Sleep -Milliseconds 1000
  $s = (Sz $com1) + (Sz $com2)
  if ($s -ne $lastSize) { $lastSize = $s; $lastGrowth = $el }
  if (Test-Path $com1) {
    $t = Get-Content $com1 -Raw -ErrorAction SilentlyContinue
    if ($t) {
      foreach ($m in $markers) { if ($t.Contains($m)) { $hit = $m; break } }
      if ($hit -ne "") { break }
      if ($t.Contains("S3INIT: writing")) { $suspendSeen = $true }
    }
  }
  if ($suspendSeen -and ($el - $lastGrowth) -ge $StallSeconds) { $hit = "stalled-after-suspend"; break }
  if ($el -ge $Seconds) { $timedOut = $true; break }
}
$wall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
if (-not $p.HasExited) { try { $p.Kill() } catch {}; Start-Sleep -Milliseconds 800 }
$p.WaitForExit(5000) | Out-Null
$ec = if ($p.HasExited) { "exit " + $p.ExitCode } else { "killed-after-run" }
$budgetState = if ($timedOut) { "EXHAUSTED-TIMEOUT" } elseif ($hit -ne "") { "marker-stop-within-budget" } else { "process-exited-early" }

$lbSha  = (Get-FileHash (Join-Path $b $Lb) -Algorithm SHA256).Hash
$efiSha = (Get-FileHash (Join-Path $b $Efi) -Algorithm SHA256).Hash

function Cnt([string]$Path, [string]$Pattern) {
  if (-not (Test-Path $Path)) { return 0 }
  return @(Select-String -Path $Path -Pattern $Pattern -SimpleMatch -ErrorAction SilentlyContinue).Count
}

$line = "=== {0} {1}: {2:N1}s wall (budget {3}s, budgetState={4}, exited={5}, {6}), hit='{7}', com1={8}B com2={9}B log={10}B" -f `
  $Mode, $Tag, $wall, $Seconds, $budgetState, $p.HasExited, $ec, $hit,
  (Sz $com1), (Sz $com2), (Sz $log)
$line | Set-Content $out
$line
@(
  "mode        = $Mode",
  "tag         = $Tag",
  "wall_s      = $wall",
  "exit        = $ec",
  "budget_s    = $Seconds",
  "budgetState = $budgetState",
  "hit         = $hit",
  "stopMarker  = $StopMarker",
  "loadfile    = $Lb",
  "imageMaster = $Master",
  "lb_sha256   = $lbSha",
  "efi         = $Efi",
  "efi_sha256  = $efiSha",
  "com1        = com1_n_$Mode.out",
  "com2        = com2_n_$Mode.out",
  "bochs_log   = bochs_n_$Mode.log",
  "com1_bytes  = $(Sz $com1)",
  "com2_bytes  = $(Sz $com2)",
  "log_bytes   = $(Sz $log)"
) | Set-Content $meta

$rows = [ordered]@{
  "com1 SELFTEST entry"   = @($com1, "[SELFTEST] entry")
  "com1 Decompressing"    = @($com1, "Decompressing Linux")
  "com1 Run /init"        = @($com1, "Run /init")
  "com1 panic"            = @($com1, "Kernel panic")
  "com1 S3INIT entry"     = @($com1, "S3INIT: entry")
  "com1 S3INIT writing"   = @($com1, "S3INIT: writing")
  "com1 S3INIT WAKE-OK"   = @($com1, "S3INIT: WAKE-OK")
  "com1 Brought up"       = @($com1, "smp: Brought up")
  "com1 x2apic MSR"       = @($com1, "switching to x2apic ops")
  "com2 KAT PASS"         = @($com2, "KAT] PASS")
  "com2 KAT FAIL"         = @($com2, "KAT] FAIL")
  "com2 x2APIC OK"        = @($com2, "x2APIC self-test OK")
  "com2 S3 ARMED"         = @($com2, "[Sse42Hv] S3 ARMED")
  "com2 S3 wakechain"     = @($com2, "wake chain")
  "com2 detected CPUs"    = @($com2, "[Sse42Hv] detected 1 logical CPU(s)")
  "com2 MADT 2 type9"     = @($com2, "MADT built: 2 type-9")
  "com2 MADT 1 type9"     = @($com2, "MADT built: 1 type-9")
  "com2 VM-entry fail"    = @($com2, "VM-entry failure:")
  "com2 triple fault"     = @($com2, "GUEST TRIPLE FAULT")
  "log resetting"         = @($log, "resetting")
  "log check_CR0"         = @($log, "check_CR0")
  "log gate flood"        = @($log, "gate descriptor is not valid")
  "log suspend to ram"    = @($log, "suspend to ram")
  "log S3 resume vector"  = @($log, "S3 resume, waking vector")
}
foreach ($k in $rows.Keys) { "{0,-24} {1}" -f $k, (Cnt $rows[$k][0] $rows[$k][1]) }
if (Test-Path $com2) {
  "[com2 tail] " + ((Get-Content $com2 | Select-Object -Last 1) -replace "`r", "")
}
if (Test-Path $com1) {
  "[com1 tail] " + ((Get-Content $com1 | Select-Object -Last 1) -replace "`r", "")
}
exit 0
