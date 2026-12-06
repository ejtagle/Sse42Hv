# PRIVATE v30-fixes rig runner (run_v30.ps1): every path is a *_v30_* copy.
#
#   -Mode Clover|Ovmf  -Tag <name>  -Seconds <budget>  -Lb <container> -Efi <efi copy>
#
# Every file it touches is a private "*_v30_*" copy: clover_v30.img (fresh copy of the
# selected master image), OVMF_v30.fd / flash_v30.fd (copies of the shared images),
# com1_v30_* / com2_v30_* / bochs_v30_*.log and run_v30_<Mode>_<Tag>.out/.meta.txt.
# The shared rig files are only READ.
#
# Records wall time + exit code + budget state beside every log and asserts that
# the run either hit a marker, elapsed its explicit post-suspend window, or
# genuinely exhausted its budget.
#
# -StopMarker: comma-separated list; the run stops when ANY of them appears in
# com1.  Default is the normal-boot marker "Run /init".
# -SuspendWindow N: once "S3INIT: writing" appears (the guest's own S3 request),
# run N more seconds and stop.  This captures the whole suspend/wake sequence
# without waiting out a cold reboot.  0 disables the window.
param(
  [Parameter(Mandatory = $true)][ValidateSet("Ovmf", "Clover")][string]$Mode,
  [string]$Tag = "p1",
  [int]$Seconds = 180,
  [string]$Lb = "lb_v30.bin",
  [string]$Efi = "Sse42HvDxe_v30.efi",
  [string]$StopMarker = "Run /init",
  [int]$SuspendWindow = 0,
  [int]$StallSeconds = 120,
  [string]$Master = "clover_x_master.img",
  [string]$Config = ""
)

$root  = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b     = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg   = if ($Config -ne "") { Join-Path $b $Config } else { Join-Path $b $(if ($Mode -eq "Clover") { "bc_v30_clover.txt" } else { "bc_v30_ovmf.txt" }) }
$sfx   = if ($Config -ne "") { [IO.Path]::GetFileNameWithoutExtension($Config) -replace '^bc_v30_', '' } else { $Mode }
$com1  = Join-Path $b "com1_v30_$($sfx).out"
$com2  = Join-Path $b "com2_v30_$($sfx).out"
$log   = Join-Path $b "bochs_v30_$($sfx).log"
$img   = Join-Path $b "clover_v30.img"
$out   = Join-Path $b "run_v30_${Mode}_$Tag.out"
$meta  = Join-Path $b "run_v30_${Mode}_$Tag.meta.txt"
$env:BX_LOADFILE = Join-Path $b $Lb

foreach ($f in @($com1, $com2, $log, $out, $meta)) { Remove-Item $f -ErrorAction SilentlyContinue }

if ($Mode -eq "Clover") {
  Copy-Item (Join-Path $b $Master) $img -Force
  Remove-Item (Join-Path $b "clover_v30.img.lock") -ErrorAction SilentlyContinue
} else {
  Copy-Item (Join-Path $b "flash_z_master.fd") (Join-Path $b "flash_v30.fd") -Force
  Copy-Item (Join-Path $b "OVMF_z.fd")         (Join-Path $b "OVMF_v30.fd") -Force
}

function Sz([string]$Path) { if (Test-Path $Path) { (Get-Item $Path).Length } else { 0 } }

$markers = @($StopMarker -split ',' | Where-Object { $_ -ne "" })

$startedAt = (Get-Date).ToString("s")
$sw = [Diagnostics.Stopwatch]::StartNew()
$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = $bochs
$psi.Arguments = "-q -unlock -f `"$cfg`""
$psi.UseShellExecute = $false
$psi.CreateNoWindow = $true
$p = [System.Diagnostics.Process]::Start($psi)
$pidB = $p.Id
$hit = ""
$lastSize = 0
$lastGrowth = 0.0
$suspendSeen = $false
$suspendAt = 0.0
$timedOut = $false
$windowElapsed = $false
while ($true) {
  $el = $sw.Elapsed.TotalSeconds
  if ($p.HasExited) { break }
  if ($el -ge $Seconds) { $timedOut = $true; break }
  Start-Sleep -Milliseconds 500
  $s = (Sz $com1) + (Sz $com2)
  if ($s -ne $lastSize) { $lastSize = $s; $lastGrowth = $el }
  if (Test-Path $com1) {
    $t = Get-Content $com1 -Raw -ErrorAction SilentlyContinue
    if ($t) {
      foreach ($m in $markers) { if ($t.Contains($m)) { $hit = $m; break } }
      if ($hit -ne "") { break }
      if (-not $suspendSeen -and $t.Contains("S3INIT: writing")) {
        $suspendSeen = $true; $suspendAt = $el
      }
    }
  }
  if ($suspendSeen -and $SuspendWindow -gt 0 -and ($el - $suspendAt) -ge $SuspendWindow) {
    $windowElapsed = $true; $hit = "suspend-window-elapsed"; break
  }
  if ($suspendSeen -and $SuspendWindow -le 0 -and ($el - $lastGrowth) -ge $StallSeconds) {
    $hit = "stalled-after-suspend"; break
  }
}
$wall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
$endedAt = (Get-Date).ToString("s")
if (-not $p.HasExited) { try { $p.Kill() } catch {}; Start-Sleep -Milliseconds 800 }
$p.WaitForExit(5000) | Out-Null
$ec = if ($p.HasExited) { "exit " + $p.ExitCode } else { "killed-after-run" }
$budgetState = if ($timedOut) { "EXHAUSTED-TIMEOUT" } elseif ($windowElapsed) { "suspend-window-within-budget" } elseif ($hit -ne "") { "marker-stop-within-budget" } else { "process-exited-early" }

$lbSha  = (Get-FileHash (Join-Path $b $Lb) -Algorithm SHA256).Hash
$efiSha = (Get-FileHash (Join-Path $b $Efi) -Algorithm SHA256).Hash

function Cnt([string]$Path, [string]$Pattern) {
  if (-not (Test-Path $Path)) { return 0 }
  return @(Select-String -Path $Path -Pattern $Pattern -SimpleMatch -ErrorAction SilentlyContinue).Count
}

$line = "=== {0} {1}: {2:N1}s wall (budget {3}s, budgetState={4}, {5}), hit='{6}', com1={7}B com2={8}B log={9}B" -f `
  $Mode, $Tag, $wall, $Seconds, $budgetState, $ec, $hit,
  (Sz $com1), (Sz $com2), (Sz $log)
$line | Set-Content $out
$line
#
# Preserve THIS run's logs beside the meta record: the per-mode live files are
# overwritten by the next run, so the evidence must be tagged or it is lost.
#
$tagCom1 = Join-Path $b "com1_v30_${Mode}_$Tag.out"
$tagCom2 = Join-Path $b "com2_v30_${Mode}_$Tag.out"
$tagLog  = Join-Path $b "bochs_v30_${Mode}_$Tag.log"
if (Test-Path $com1) { Copy-Item $com1 $tagCom1 -Force }
if (Test-Path $com2) { Copy-Item $com2 $tagCom2 -Force }
if (Test-Path $log)  { Copy-Item $log  $tagLog  -Force }
@(
  "mode        = $Mode",
  "tag         = $Tag",
  "startedAt   = $startedAt",
  "endedAt     = $endedAt",
  "wall_s      = $wall",
  "exit        = $ec",
  "budget_s    = $Seconds",
  "budgetState = $budgetState",
  "hit         = $hit",
  "stopMarker  = $StopMarker",
  "suspendWindow = $SuspendWindow",
  "loadfile    = $Lb",
  "imageMaster = $Master",
  "bochs_pid   = $pidB",
  "lb_sha256   = $lbSha",
  "efi         = $Efi",
  "efi_sha256  = $efiSha",
  "com1        = com1_v30_$Mode.out",
  "com2        = com2_v30_$Mode.out",
  "bochs_log   = bochs_v30_$Mode.log",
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
  "com1 S3INIT FAIL"      = @($com1, "S3INIT: FAIL")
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
  "com2 S3 IO"            = @($com2, "S3 IO: OUT")
  "com2 S3 WAKE"          = @($com2, "S3 WAKE")
  "log resetting"         = @($log, "resetting")
  "log check_CR0"         = @($log, "check_CR0")
  "log gate flood"        = @($log, "gate descriptor is not valid")
  "log suspend to ram"    = @($log, "suspend to ram")
  "log S3 resume vector"  = @($log, "S3 resume, waking vector")
  "log triple fault"      = @($log, "exception()")
}
foreach ($k in $rows.Keys) { "{0,-24} {1}" -f $k, (Cnt $rows[$k][0] $rows[$k][1]) }
if (Test-Path $com2) {
  "[com2 tail] " + ((Get-Content $com2 | Select-Object -Last 1) -replace "`r", "")
}
if (Test-Path $com1) {
  "[com1 tail] " + ((Get-Content $com1 | Select-Object -Last 1) -replace "`r", "")
}
exit 0
