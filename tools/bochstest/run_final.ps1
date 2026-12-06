# PRIVATE final verification rig (run_final) for the committed Task 2 driver.
#   -Mode Ovmf   : private OVMF_z.fd + flash_final.fd + lb_final.bin, wait for "Run /init"
#   -Mode Clover : private clover_final.img (fresh copy of clover_x_master.img) + lb_final.bin
# Every file it touches is a private "*_final*" copy; the shared rig files
# (OVMF_x.fd, flash_x_master.fd, clover_x_master.img, bc_x_*.txt) are only read.
# Records wall time + exit code + budget state beside every log.
param(
  [Parameter(Mandatory = $true)][ValidateSet("Ovmf", "Clover")][string]$Mode,
  [string]$Tag = "z1",
  [int]$Seconds = 240,
  [string]$Lb = "lb_final.bin",
  [string]$Efi = "Sse42HvDxe_final.efi"
)

$root  = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b     = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg   = Join-Path $b $(if ($Mode -eq "Clover") { "bc_final_clover.txt" } else { "bc_final_ovmf.txt" })
$com1  = Join-Path $b "com1_final_$($Mode).out"
$com2  = Join-Path $b "com2_final_$($Mode).out"
$log   = Join-Path $b "bochs_final_$($Mode).log"
$img   = Join-Path $b "clover_final.img"
$out   = Join-Path $b "run_final_${Mode}_$Tag.out"
$meta  = Join-Path $b "run_final_${Mode}_$Tag.meta.txt"
$env:BX_LOADFILE = Join-Path $b $Lb

foreach ($f in @($com1, $com2, $log, $out, $meta)) { Remove-Item $f -ErrorAction SilentlyContinue }

if ($Mode -eq "Clover") {
  Copy-Item (Join-Path $b "clover_x_master.img") $img -Force
  Remove-Item (Join-Path $b "clover_final.img.lock") -ErrorAction SilentlyContinue
} else {
  Copy-Item (Join-Path $b "flash_z_master.fd") (Join-Path $b "flash_final.fd") -Force
}

function Sz([string]$Path) { if (Test-Path $Path) { (Get-Item $Path).Length } else { 0 } }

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
$smpSeen = $false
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
      if ($t.Contains("Run /init")) { $hit = "Run /init"; break }
      if ($t.Contains("Kernel panic")) { $hit = "panic"; break }
      if ($t.Contains("Booting SMP configuration")) { $smpSeen = $true }
    }
  }
  if ($smpSeen -and ($el - $lastGrowth) -ge 90.0) { $hit = "stalled"; break }
  if ($el -ge $Seconds) { $timedOut = $true; break }
}
$wall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
if (-not $p.HasExited) { try { $p.Kill() } catch {}; Start-Sleep -Milliseconds 800 }
$p.WaitForExit(5000) | Out-Null
$ec = if ($p.HasExited) { "exit " + $p.ExitCode } else { "killed-after-run" }
$budgetState = if ($timedOut) { "EXHAUSTED-TIMEOUT" } elseif ($hit -ne "") { "marker-stop-within-budget" } else { "process-exited-early" }

$lbSha  = (Get-FileHash (Join-Path $b $Lb) -Algorithm SHA256).Hash
$efiSha = (Get-FileHash (Join-Path $b $Efi) -Algorithm SHA256).Hash
$imgSha = if ($Mode -eq "Clover" -and (Test-Path $img)) { (Get-FileHash $img -Algorithm SHA256).Hash } else { "" }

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
  "budgetState = $budgetState",
  "hit         = $hit",
  "loadfile    = $Lb",
  "lb_sha256   = $lbSha",
  "efi         = $Efi",
  "efi_sha256  = $efiSha",
  "com1        = com1_final_$Mode.out",
  "com2        = com2_final_$Mode.out",
  "bochs_log   = bochs_final_$Mode.log",
  "com1_bytes  = $(Sz $com1)",
  "com2_bytes  = $(Sz $com2)",
  "log_bytes   = $(Sz $log)"
) | Set-Content $meta
if ($imgSha -ne "") { "img_sha256  = $imgSha" | Add-Content $meta }

$rows = [ordered]@{
  "com1 SELFTEST entry"   = @($com1, "[SELFTEST] entry")
  "com1 timer fired"      = @($com1, "[SELFTEST] timer fired - booting kernel")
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
  "com2 platform CPUs"    = @($com2, "[Sse42Hv] platform: firmware MADT enumerates")
  "com2 self-start ok"    = @($com2, "[Sse42Hv] AP self-start: CPU")
  "com2 x2apic lock"      = @($com2, "x2APIC platform locked")
  "com2 MADT 2 type9"     = @($com2, "MADT built: 2 type-9")
  "com2 MADT 1 type9"     = @($com2, "MADT built: 1 type-9")
  "com2 VM-entry fail"    = @($com2, "VM-entry failure:")
  "com2 triple fault"     = @($com2, "GUEST TRIPLE FAULT")
  "com2 reset request"    = @($com2, "platform reset")
  "com2 A20 clear try"    = @($com2, "guest tried to CLEAR A20")
  "log resetting"         = @($log, "resetting")
  "log check_CR0"         = @($log, "check_CR0")
  "log gate flood"        = @($log, "gate descriptor is not valid")
  "log suspend to ram"    = @($log, "suspend to ram")
}
foreach ($k in $rows.Keys) { "{0,-24} {1}" -f $k, (Cnt $rows[$k][0] $rows[$k][1]) }
if (Test-Path $com1) {
  "[com1 tail] " + ((Get-Content $com1 | Select-Object -Last 1) -replace "`r", "")
}
if (Test-Path $com2) {
  "[com2 tail] " + ((Get-Content $com2 | Select-Object -Last 1) -replace "`r", "")
}
exit 0

