# PRIVATE investigation rig (run_xa) for the Clover AP self-start INIT/SIPI work.
#
#   -Mode Clover|Ovmf  -Tag <name>  -Seconds <budget>  -Lb <container> -Efi <efi>
#   -Config <bc_q_*.txt>  -Diag   (sets BX_INIT_DIAG=1 for the diagnostic Bochs)
#   -Bochs <exe>     (default: the shared obj-release bochs.exe)
#   -Master <img>    (Clover master image, read-only source)
#
# Every file it touches is a private "*_xa*" copy: clover_xa.img (fresh copy of
# the selected master image), OVMF_xa.fd / flash_xa.fd (copies of the shared
# images), com1_q_* / com2_q_* / bochs_q_*.log and run_q_<Mode>_<Tag>.out/.meta.txt.
# The shared rig files are only READ.  Wall time, exit code and budget state are
# recorded beside every log; the run asserts it hit a marker or exhausts the
# explicit budget.
param(
  [Parameter(Mandatory = $true)][ValidateSet("Ovmf", "Clover")][string]$Mode,
  [string]$Tag = "q1",
  [int]$Seconds = 240,
  [string]$Lb = "lb_xa.bin",
  [string]$Efi = "Sse42HvDxe_xa.efi",
  [string]$Config = "",
  [string]$Master = "clover_n_s3_master.img",
  [string]$StopMarker = "Run /init",
  [switch]$Diag,
  [string]$Bochs = ""
)

$root  = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b     = Join-Path $root "bochstest"
$bochs = if ($Bochs -ne "") { $Bochs } else { Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe" }
$cfg   = if ($Config -ne "") { Join-Path $b $Config } else { Join-Path $b $(if ($Mode -eq "Clover") { "bc_xa_clover.txt" } else { "bc_xa_ovmf.txt" }) }
$com1  = Join-Path $b "com1_xa_$($Mode).out"
$com2  = Join-Path $b "com2_xa_$($Mode).out"
$log   = Join-Path $b "bochs_xa_$($Mode).log"
$img   = Join-Path $b "clover_xa.img"
$out   = Join-Path $b "run_xa_${Mode}_$Tag.out"
$meta  = Join-Path $b "run_xa_${Mode}_$Tag.meta.txt"
$env:BX_LOADFILE = Join-Path $b $Lb
if ($Diag) { $env:BX_INIT_DIAG = "1" } else { Remove-Item Env:BX_INIT_DIAG -ErrorAction SilentlyContinue }

foreach ($f in @($com1, $com2, $log, $out, $meta)) { Remove-Item $f -ErrorAction SilentlyContinue }

if ($Mode -eq "Clover") {
  Copy-Item (Join-Path $b $Master) $img -Force
  Remove-Item (Join-Path $b "clover_xa.img.lock") -ErrorAction SilentlyContinue
} else {
  Copy-Item (Join-Path $b "flash_z_master.fd") (Join-Path $b "flash_xa.fd") -Force
  Copy-Item (Join-Path $b "OVMF_z.fd")         (Join-Path $b "OVMF_xa.fd") -Force
}

function Sz([string]$Path) { if (Test-Path $Path) { (Get-Item $Path).Length } else { 0 } }

$markers = @($StopMarker -split ',' | Where-Object { $_ -ne "" })

$startedAt = (Get-Date).ToString("s")
$sw = [Diagnostics.StopWatch]::StartNew()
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
$timedOut = $false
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
    }
  }
}
$wall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
$endedAt = (Get-Date).ToString("s")
if (-not $p.HasExited) { try { $p.Kill() } catch {}; Start-Sleep -Milliseconds 800 }
$p.WaitForExit(5000) | Out-Null
$ec = if ($p.HasExited) { "exit " + $p.ExitCode } else { "killed-after-run" }
$budgetState = if ($timedOut) { "EXHAUSTED-TIMEOUT" } elseif ($hit -ne "") { "marker-stop-within-budget" } else { "process-exited-early" }

$lbSha  = (Get-FileHash (Join-Path $b $Lb) -Algorithm SHA256).Hash
if (Test-Path (Join-Path $b $Efi)) { $efiSha = (Get-FileHash (Join-Path $b $Efi) -Algorithm SHA256).Hash } else { $efiSha = "n/a" }
$imgSha = if ($Mode -eq "Clover" -and (Test-Path $img)) { (Get-FileHash $img -Algorithm SHA256).Hash } else { "" }

function Cnt([string]$Path, [string]$Pattern) {
  if (-not (Test-Path $Path)) { return 0 }
  return @(Select-String -Path $Path -Pattern $Pattern -SimpleMatch -ErrorAction SilentlyContinue).Count
}

$line = "=== {0} {1}: {2:N1}s wall (budget {3}s, budgetState={4}, {5}), hit='{6}', com1={7}B com2={8}B log={9}B" -f `
  $Mode, $Tag, $wall, $Seconds, $budgetState, $ec, $hit,
  (Sz $com1), (Sz $com2), (Sz $log)
$line | Set-Content $out
$line
$tagCom1 = Join-Path $b "com1_xa_${Mode}_$Tag.out"
$tagCom2 = Join-Path $b "com2_xa_${Mode}_$Tag.out"
$tagLog  = Join-Path $b "bochs_xa_${Mode}_$Tag.log"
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
  "loadfile    = $Lb",
  "imageMaster = $Master",
  "bochs_exe   = $bochs",
  "bochs_pid   = $pidB",
  "lb_sha256   = $lbSha",
  "efi         = $Efi",
  "efi_sha256  = $efiSha",
  "com1        = com1_xa_$Mode.out",
  "com2        = com2_xa_$Mode.out",
  "bochs_log   = bochs_xa_$Mode.log",
  "com1_bytes  = $(Sz $com1)",
  "com2_bytes  = $(Sz $com2)",
  "log_bytes   = $(Sz $log)"
) | Set-Content $meta
if ($imgSha -ne "") { "img_sha256  = $imgSha" | Add-Content $meta }

$rows = [ordered]@{
  "com1 SELFTEST entry"   = @($com1, "[SELFTEST] entry")
  "com1 Decompressing"    = @($com1, "Decompressing Linux")
  "com1 Run /init"        = @($com1, "Run /init")
  "com1 panic"            = @($com1, "Kernel panic")
  "com1 Brought up"       = @($com1, "smp: Brought up")
  "com1 Brought up 2"     = @($com1, "1 node, 2 CPUs")
  "com1 CPU1 failed"      = @($com1, "CPU1 failed to report alive")
  "com1 x2apic MSR"       = @($com1, "switching to x2apic ops")
  "com2 KAT PASS"         = @($com2, "KAT] PASS")
  "com2 KAT FAIL"         = @($com2, "KAT] FAIL")
  "com2 x2APIC OK"        = @($com2, "x2APIC self-test OK")
  "com2 S3 ARMED"         = @($com2, "[Sse42Hv] S3 ARMED")
  "com2 detected CPUs"    = @($com2, "[Sse42Hv] detected 1 logical CPU(s)")
  "com2 MADT 2 type9"     = @($com2, "MADT built: 2 type-9")
  "com2 MADT 1 type9"     = @($com2, "MADT built: 1 type-9")
  "com2 VM-entry fail"    = @($com2, "VM-entry failure:")
  "com2 triple fault"     = @($com2, "GUEST TRIPLE FAULT")
  "com2 self-start ok"    = @($com2, "AP self-start: CPU")
  "com2 INIT exits"       = @($com2, "INIT exit:")
  "com2 SIPI exits"       = @($com2, "SIPI exit")
  "log resetting"         = @($log, "resetting")
  "log check_CR0"         = @($log, "check_CR0")
  "log gate flood"        = @($log, "gate descriptor is not valid")
  "log DIAG deliver_INIT" = @($log, "DIAG deliver_INIT")
  "log DIAG deliver_SIPI" = @($log, "DIAG deliver_SIPI")
  "log DIAG VMexit INIT"  = @($log, "DIAG VMexit: cpu1 reason=3")
  "log DIAG VMexit SIPI"  = @($log, "DIAG VMexit: cpu1 reason=4")
  "log started-not-halted"= @($log, "was not halted at that time")
}
foreach ($k in $rows.Keys) { "{0,-24} {1}" -f $k, (Cnt $rows[$k][0] $rows[$k][1]) }
if (Test-Path $com2) {
  "[com2 tail] " + ((Get-Content $com2 | Select-Object -Last 1) -replace "`r", "")
}
if (Test-Path $com1) {
  "[com1 tail] " + ((Get-Content $com1 | Select-Object -Last 1) -replace "`r", "")
}
exit 0


