# PRIVATE verification rig for the PUSHFD/E1 continuation (run_u).
#   -Ovmf  : private OVMF_u.fd + flash_u.fd + lb_u.bin, wait for "Run /init"
#   -Clover: private clover_u.img (freshly copied from clover_u_master.img)
# Every file it touches is a private "*_u_*" copy; the shared rig files
# (clover_bios.img, flash_st.fd, OVMF_st.fd, clover_*_master.img, *_t_*/*_s_*)
# are never written.
#
# Records wall time + budget accounting + exit state beside every log.
param(
  [Parameter(Mandatory = $true)][ValidateSet("Ovmf", "Clover")][string]$Mode,
  [string]$Tag = "u1",
  [int]$Seconds = 0,
  [string]$Lb = "lb_u.bin",
  [int]$StallSeconds = 0,
  [switch]$KeepImage
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
if ($Mode -eq "Ovmf") {
  $cfg  = Join-Path $b "bc_u_ovmf.txt"
  $com1 = Join-Path $b "com1_u_st.out"
  $com2 = Join-Path $b "com2_u_st.out"
  $log  = Join-Path $b "bochs_u_st.log"
} else {
  $cfg  = Join-Path $b "bc_u_clover.txt"
  $com1 = Join-Path $b "com1_u_st.out"
  $com2 = Join-Path $b "com2_u_st.out"
  $log  = Join-Path $b "bochs_u_st.log"
}
$out  = Join-Path $b "run_u_$($Mode)_$Tag.out"
$err  = Join-Path $b "run_u_$($Mode)_$Tag.err"
$env:BX_LOADFILE = Join-Path $b $Lb

if ($Seconds -le 0) { $Seconds = if ($Mode -eq "Ovmf") { 200 } else { 200 } }
foreach ($f in @($com1, $com2, $log, $out, $err)) { Remove-Item $f -ErrorAction SilentlyContinue }

if ($Mode -eq "Clover") {
  if (-not $KeepImage) {
    Copy-Item (Join-Path $b "clover_u_master.img") (Join-Path $b "clover_u.img") -Force
  }
  Remove-Item (Join-Path $b "clover_u.img.lock") -ErrorAction SilentlyContinue
} else {
  Copy-Item (Join-Path $b "flash_u_master.fd") (Join-Path $b "flash_u.fd") -Force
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
$stalledAt = 0.0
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
  if ($smpSeen -and $StallSeconds -gt 0 -and ($el - $lastGrowth) -ge $StallSeconds) {
    $hit = "stalled"; $stalledAt = $el; break
  }
  if ($el -ge $Seconds) { $timedOut = $true; break }
}
$wall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
if (-not $p.HasExited) { try { $p.Kill() } catch {}; Start-Sleep -Milliseconds 800 }
$p.WaitForExit(5000) | Out-Null
$ec = if ($p.HasExited) { "exit " + $p.ExitCode } else { "killed-after-run" }
$budgetState = if ($timedOut) { "EXHAUSTED-TIMEOUT" } elseif ($hit -ne "") { "marker-stop-within-budget" } else { "process-exited-early" }

# archive this run's artifacts under the tag
foreach ($pair in @(@($com1, "com1_u_$($Mode)_$Tag.out"), @($com2, "com2_u_$($Mode)_$Tag.out"),
                    @($log, "bochs_u_$($Mode)_$Tag.log"))) {
  if (Test-Path $pair[0]) { Copy-Item $pair[0] (Join-Path $b $pair[1]) -Force }
}

function Cnt([string]$Path, [string]$Pattern) {
  if (-not (Test-Path $Path)) { return 0 }
  return @(Select-String -Path $Path -Pattern $Pattern -SimpleMatch -ErrorAction SilentlyContinue).Count
}

"=== {0} {1}: {2:N1}s wall (budget {3}s, budgetState={4}, exited={5}, {6}), hit='{7}', stallAt={8:N1} lastOutput={9:N1}s ago, com1={10}B com2={11}B log={12}B" -f `
  $Mode, $Tag, $wall, $Seconds, $budgetState, $p.HasExited, $ec, $hit, $stalledAt, ($wall - $lastGrowth), `
  (Sz $com1), (Sz $com2), (Sz $log)
"lb={0} sha256={1}" -f $Lb, (Get-FileHash (Join-Path $b $Lb) -Algorithm SHA256).Hash
if ($Mode -eq "Ovmf") {
  $rows = [ordered]@{
    "com1 SELFTEST entry"   = @($com1, "[SELFTEST] entry")
    "com1 timer fired"      = @($com1, "[SELFTEST] timer fired - booting kernel")
    "com1 Decompressing"    = @($com1, "Decompressing Linux")
    "com1 Run /init"        = @($com1, "Run /init")
    "com1 panic"            = @($com1, "Kernel panic")
    "com1 SMP line"         = @($com1, "Booting SMP configuration")
    "com1 Brought up"       = @($com1, "smp: Brought up")
    "com1 Brought up 2"     = @($com1, "1 node, 2 CPUs")
    "com1 CPU1 failed"      = @($com1, "CPU1 failed to report alive")
    "com1 x2apic enabled"   = @($com1, "x2apic: enabled by BIOS")
    "com1 physical x2apic"  = @($com1, "physical x2apic")
    "com2 KAT PASS"         = @($com2, "KAT] PASS")
    "com2 KAT FAIL"         = @($com2, "KAT] FAIL")
    "com2 x2APIC OK"        = @($com2, "x2APIC self-test OK")
    "com2 S3 ARMED"         = @($com2, "[Sse42Hv] S3 ARMED")
    "com2 2 type-9"         = @($com2, "2 type-9")
    "com2 VM-entry fail"    = @($com2, "VM-entry failure:")
    "com2 triple fault"     = @($com2, "GUEST TRIPLE FAULT")
    "com2 reset request"    = @($com2, "platform reset")
    "com2 root NMI"         = @($com2, "root NMI:")
    "com2 hv CPUID leaf OK" = @($com2, "guest CPUID hypervisor leaf OK")
  }
} else {
  $rows = [ordered]@{
    "com1 SELFTEST entry"   = @($com1, "[SELFTEST] entry")
    "com1 timer fired"      = @($com1, "[SELFTEST] timer fired - booting kernel")
    "com1 Decompressing"    = @($com1, "Decompressing Linux")
    "com1 Run /init"        = @($com1, "Run /init")
    "com1 panic"            = @($com1, "Kernel panic")
    "com1 SMP line"         = @($com1, "Booting SMP configuration")
    "com1 Brought up"       = @($com1, "smp: Brought up")
    "com1 Brought up 2"     = @($com1, "1 node, 2 CPUs")
    "com1 CPU1 failed"      = @($com1, "CPU1 failed to report alive")
    "log resetting"         = @($log, "resetting")
    "log 3rd (13) exception"= @($log, "3rd (13) exception")
    "log check_CR0"         = @($log, "check_CR0")
    "log gate flood"        = @($log, "gate descriptor is not valid")
    "com2 KAT PASS"         = @($com2, "KAT] PASS")
    "com2 KAT FAIL"         = @($com2, "KAT] FAIL")
    "com2 VM-entry fail"    = @($com2, "VM-entry failure:")
    "com2 triple fault"     = @($com2, "GUEST TRIPLE FAULT")
    "com2 reset request"    = @($com2, "platform reset")
    "com2 root NMI"         = @($com2, "root NMI:")
  }
}
foreach ($k in $rows.Keys) { "{0,-26} {1}" -f $k, (Cnt $rows[$k][0] $rows[$k][1]) }
if (Test-Path $com1) {
  "[com1 tail] " + ((Get-Content $com1 | Select-Object -Last 1) -replace "`r", "")
}
if (Test-Path $com2) {
  "[com2 tail] " + ((Get-Content $com2 | Select-Object -Last 1) -replace "`r", "")
}
exit 0
