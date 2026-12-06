# PRIVATE master-critical Linux rig runner: every path is a *_master_<tag>* copy.
#
#   -Mode Clover|Ovmf  -Tag <name>  -Seconds <budget>  -Lb <container> -Efi <efi>
#
# Modelled on bochstest\run_v28.ps1 but with its own filenames/config copies, so
# it can never race another agent's *_v28_* files (bochs runs are serialized
# anyway; this is about evidence).
param(
  [Parameter(Mandatory = $true)][ValidateSet("Ovmf", "Clover")][string]$Mode,
  [Parameter(Mandatory = $true)][string]$Tag,
  [int]$Seconds = 360,
  [string]$Lb = "lb_v30.bin",
  [string]$Efi = "Sse42HvDxe_masterlin.efi",
  [string]$StopMarker = "Run /init",
  [int]$SuspendWindow = 0,
  [int]$StallSeconds = 120,
  [string]$Master = "clover_x_master.img",
  [string]$BaseConfig = ""
)

$ErrorActionPreference = "Stop"
$root  = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b     = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$base  = if ($BaseConfig -ne "") { Join-Path $b $BaseConfig } else {
            if ($Mode -eq "Clover") { Join-Path $b "bc_v28_clover.txt" } else { Join-Path $b "bc_v28_ovmf.txt" } }

$busy = @(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'" -ErrorAction SilentlyContinue)
if ($busy.Count -gt 0) { throw "refusing to start: a rig is already running" }

$cfg = Join-Path $b "bc_master_$Tag.txt"
$com1 = Join-Path $b "com1_master_$Tag.out"
$com2 = Join-Path $b "com2_master_$Tag.out"
$log  = Join-Path $b "bochs_master_$Tag.log"
$runOut = Join-Path $b "run_master_${Mode}_$Tag.out"
$meta = Join-Path $b "run_master_${Mode}_$Tag.meta.txt"
$img  = Join-Path $b "clover_master_$Tag.img"
$art  = Join-Path $root "symbols\kd\master_$Tag"
$env:BX_LOADFILE = Join-Path $b $Lb

foreach ($f in @($com1, $com2, $log, $runOut, $meta)) { Remove-Item $f -ErrorAction SilentlyContinue }
New-Item -ItemType Directory -Force -Path $art | Out-Null

# Private firmware / disk image, and rewrite every path in the config copy.
$txt = Get-Content $base -Raw
if ($Mode -eq "Clover") {
  Copy-Item (Join-Path $b $Master) $img -Force
  Remove-Item "$img.lock" -ErrorAction SilentlyContinue
  $txt = $txt -replace 'clover_v28\.img', "clover_master_$Tag.img"
} else {
  Copy-Item (Join-Path $b "flash_z_master.fd") (Join-Path $b "flash_master_$Tag.fd") -Force
  Copy-Item (Join-Path $b "OVMF_z.fd")         (Join-Path $b "OVMF_master_$Tag.fd") -Force
  $txt = $txt -replace 'OVMF_v28\.fd', "OVMF_master_$Tag.fd"
  $txt = $txt -replace 'flash_v28\.fd', "flash_master_$Tag.fd"
}
$txt = $txt -replace 'com1_v28_[A-Za-z0-9_]+\.out', "com1_master_$Tag.out"
$txt = $txt -replace 'com2_v28_[A-Za-z0-9_]+\.out', "com2_master_$Tag.out"
$txt = $txt -replace 'bochs_v28_[A-Za-z0-9_]+\.log', "bochs_master_$Tag.log"
Set-Content -Path $cfg -Value $txt -NoNewline

function Sz([string]$Path) { if (Test-Path $Path) { (Get-Item $Path).Length } else { 0 } }

$markers = @($StopMarker -split ',' | Where-Object { $_ -ne "" })
$startedAt = (Get-Date).ToString("o")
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
if (-not $p.HasExited) { try { $p.Kill() } catch {}; Start-Sleep -Milliseconds 800 }
$p.WaitForExit(5000) | Out-Null
$ec = if ($p.HasExited) { "exit " + $p.ExitCode } else { "killed-after-run" }
$budgetState = if ($timedOut) { "EXHAUSTED-TIMEOUT" } elseif ($windowElapsed) { "suspend-window-within-budget" } elseif ($hit -ne "") { "marker-stop-within-budget" } else { "process-exited-early" }

$lbSha  = if (Test-Path (Join-Path $b $Lb)) { (Get-FileHash (Join-Path $b $Lb) -Algorithm SHA256).Hash } else { "" }
$efiSha = if (Test-Path (Join-Path $b $Efi)) { (Get-FileHash (Join-Path $b $Efi) -Algorithm SHA256).Hash } else { "" }

function Cnt([string]$Path, [string]$Pattern) {
  if (-not (Test-Path $Path)) { return 0 }
  return @(Select-String -Path $Path -Pattern $Pattern -SimpleMatch -ErrorAction SilentlyContinue).Count
}

$line = "=== {0} {1}: {2:N1}s wall (budget {3}s, budgetState={4}, {5}), hit='{6}', com1={7}B com2={8}B log={9}B" -f `
  $Mode, $Tag, $wall, $Seconds, $budgetState, $ec, $hit, (Sz $com1), (Sz $com2), (Sz $log)
$line | Set-Content $runOut
$line

$tagCom1 = Join-Path $b "com1_master_${Mode}_$Tag.out"
$tagCom2 = Join-Path $b "com2_master_${Mode}_$Tag.out"
$tagLog  = Join-Path $b "bochs_master_${Mode}_$Tag.log"
if (Test-Path $com1) { Copy-Item $com1 $tagCom1 -Force }
if (Test-Path $com2) { Copy-Item $com2 $tagCom2 -Force }
if (Test-Path $log)  { Copy-Item $log  $tagLog  -Force }
@(
  "mode        = $Mode",
  "tag         = $Tag",
  "startedAt   = $startedAt",
  "endedAt     = $((Get-Date).ToString('o'))",
  "wall_s      = $wall",
  "exit        = $ec",
  "budget_s    = $Seconds",
  "budgetState = $budgetState",
  "hit         = $hit",
  "stopMarker  = $StopMarker",
  "loadfile    = $Lb",
  "imageMaster = $Master",
  "bochs_pid   = $pidB",
  "lb_sha256   = $lbSha",
  "efi         = $Efi",
  "efi_sha256  = $efiSha",
  "config      = $cfg",
  "com1_bytes  = $(Sz $com1)",
  "com2_bytes  = $(Sz $com2)",
  "log_bytes   = $(Sz $log)"
) | Set-Content $meta

$rows = [ordered]@{
  "com1 Run /init"        = @($com1, "Run /init")
  "com1 panic"            = @($com1, "Kernel panic")
  "com1 S3INIT entry"     = @($com1, "S3INIT: entry")
  "com1 S3INIT writing"   = @($com1, "S3INIT: writing")
  "com1 S3INIT WAKE-OK"   = @($com1, "S3INIT: WAKE-OK")
  "com1 S3INIT FAIL"      = @($com1, "S3INIT: FAIL")
  "com1 Brought up"       = @($com1, "smp: Brought up")
  "com2 KAT PASS"         = @($com2, "KAT] PASS")
  "com2 KAT FAIL"         = @($com2, "KAT] FAIL")
  "com2 S3 ARMED"         = @($com2, "S3 ARMED")
  "com2 VM-entry fail"    = @($com2, "VM-entry failure:")
  "com2 triple fault"     = @($com2, "GUEST TRIPLE FAULT")
  "com2 GPR-BRACKET"      = @($com2, "GPR-BRACKET")
  "com2 BRACKET CHANGE"   = @($com2, "GPR-BRACKET CHANGE")
  "log check_CR0"         = @($log, "check_CR0")
  "log gate flood"        = @($log, "gate descriptor is not valid")
  "log resets"            = @($log, "resetting")
}
foreach ($k in $rows.Keys) { "{0,-24} {1}" -f $k, (Cnt $rows[$k][0] $rows[$k][1]) }

# Copy everything of value into the private artefact directory immediately.
foreach ($f in @($com1, $com2, $log, $runOut, $meta, $cfg)) {
  if (Test-Path $f) { Copy-Item $f (Join-Path $art (Split-Path $f -Leaf)) -Force }
}
if (Test-Path $com2) {
  Copy-Item $com2 (Join-Path $art "com2_final.out") -Force
}
"artefacts: $art" | Tee-Object -FilePath (Join-Path $art "WALL.txt") -Append
exit 0
