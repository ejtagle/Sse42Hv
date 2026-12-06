# PRIVATE S3-trigger verification rig (run_v), modelled on run_u.ps1.
#   - copies the private flash image, boots private OVMF_v.fd with the private
#     container lb_v.bin supplied through BX_LOADFILE, and records wall time +
#     exit state + marker counts beside every log.
# Every file it touches is a private "*_v*" copy; the shared rig files
# (OVMF_st.fd, flash_st.fd, clover_bios.img, bc_*.txt, lb_u.bin, out\*.efi)
# are never written.
param(
  [string]$Tag = "v1",
  [int]$Seconds = 300,
  [string]$Lb = "lb_v.bin",
  [int]$StallSeconds = 0
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg  = Join-Path $b "bc_v_ovmf.txt"
$com1 = Join-Path $b "com1_v_st.out"
$com2 = Join-Path $b "com2_v_st.out"
$log  = Join-Path $b "bochs_v_st.log"
$out  = Join-Path $b "run_v_$Tag.out"
$err  = Join-Path $b "run_v_$Tag.err"
$env:BX_LOADFILE = Join-Path $b $Lb

foreach ($f in @($com1, $com2, $log, $out, $err)) { Remove-Item $f -ErrorAction SilentlyContinue }
Copy-Item (Join-Path $b "flash_v_master.fd") (Join-Path $b "flash_v.fd") -Force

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
$s3At = 0.0
$s3DoneAt = 0.0
$smpSeen = $false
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
      if ($t.Contains("S3BootScriptDone") -and $s3DoneAt -eq 0.0) { $s3DoneAt = $el }
    }
  }
  if (Test-Path $com2) {
    $t2 = Get-Content $com2 -Raw -ErrorAction SilentlyContinue
    if ($t2 -and $t2.Contains("S3 test: writing") -and $s3At -eq 0.0) { $s3At = $el }
  }
  if ($s3DoneAt -gt 0.0 -and ($el - $s3DoneAt) -ge 6.0) { $hit = "S3-complete"; break }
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

foreach ($pair in @(@($com1, "com1_v_$Tag.out"), @($com2, "com2_v_$Tag.out"),
                    @($log, "bochs_v_$Tag.log"))) {
  if (Test-Path $pair[0]) { Copy-Item $pair[0] (Join-Path $b $pair[1]) -Force }
}

function Cnt([string]$Path, [string]$Pattern) {
  if (-not (Test-Path $Path)) { return 0 }
  return @(Select-String -Path $Path -Pattern $Pattern -SimpleMatch -ErrorAction SilentlyContinue).Count
}

"=== Ovmf S3 $Tag : {0:N1}s wall (budget {1}s, budgetState={2}, exited={3}, {4}), hit='{5}', s3At={6:N1}s, stallAt={7:N1}, com1={8}B com2={9}B log={10}B" -f `
  $wall, $Seconds, $budgetState, $p.HasExited, $ec, $hit, $s3At, $stalledAt, `
  (Sz $com1), (Sz $com2), (Sz $log)
"lb={0} sha256={1}" -f $Lb, (Get-FileHash (Join-Path $b $Lb) -Algorithm SHA256).Hash
if (Test-Path (Join-Path $b "Sse42HvDxe_S3TEST_v.efi")) {
  "hv sha256={0}" -f (Get-FileHash (Join-Path $b "Sse42HvDxe_S3TEST_v.efi") -Algorithm SHA256).Hash
}
$rows = [ordered]@{
  "com1 SELFTEST entry"     = @($com1, "[SELFTEST] entry")
  "com1 SELFTEST boot timer"= @($com1, "[SELFTEST] kernel boot deferred")
  "com1 timer fired"        = @($com1, "[SELFTEST] timer fired - booting kernel")
  "com1 Decompressing"      = @($com1, "Decompressing Linux")
  "com1 Run /init"          = @($com1, "Run /init")
  "com1 panic"              = @($com1, "Kernel panic")
  "com1 brought up"         = @($com1, "smp: Brought up")
  "com1 CPU1 failed"        = @($com1, "CPU1 failed to report alive")
  "com1 Enter S3 PEIM"      = @($com1, "Enter S3 PEIM")
  "com1 Waking Vector"      = @($com1, "Waking Vector")
  "com1 S3ResumeExecute"    = @($com1, "S3ResumeExecuteBootScript")
  "com1 BootScriptDispatch" = @($com1, "BootScriptExecuteDispatch")
  "com1 S3BootScriptDone"   = @($com1, "S3BootScriptDone")
  "com1 SwitchStack"        = @($com1, "Call SwitchStack()")
  "com1 loading S3Resume2Pei"= @($com1, "S3Resume2Pei.efi")
  "com2 S3 test writing"    = @($com2, "S3 test: writing")
  "com2 S3 test returned"   = @($com2, "PM1a_CNT write returned without suspending")
  "com2 S3 ENTRY"           = @($com2, "S3 ENTRY: parking")
  "com2 S3 entry parked"    = @($com2, "S3 entry: 1/1 AP(s) parked")
  "com2 S3 entry AP fail"   = @($com2, "S3 entry: AP")
  "com2 S3 RESUME"          = @($com2, "S3 RESUME: boot-script dispatch")
  "com2 S3 resume parked"   = @($com2, "S3 resume: 1/1 AP(s) parked")
  "com2 BSP re-launched"    = @($com2, "BSP re-launched into VMX non-root")
  "com2 KAT PASS"           = @($com2, "KAT] PASS")
  "com2 KAT FAIL"           = @($com2, "KAT] FAIL")
  "com2 x2APIC OK"          = @($com2, "x2APIC self-test OK")
  "com2 S3 ARMED"           = @($com2, "S3 ARMED")
  "com2 VM-entry fail"      = @($com2, "VM-entry failure:")
  "com2 triple fault"       = @($com2, "GUEST TRIPLE FAULT")
  "com2 reset request"      = @($com2, "platform reset")
  "log ACPI suspend"        = @($log, "suspend to ram")
}
foreach ($k in $rows.Keys) { "{0,-27} {1}" -f $k, (Cnt $rows[$k][0] $rows[$k][1]) }
if (Test-Path $com1) {
  "[com1 tail] " + ((Get-Content $com1 | Select-Object -Last 1) -replace "`r", "")
}
if (Test-Path $com2) {
  "[com2 tail] " + ((Get-Content $com2 | Select-Object -Last 1) -replace "`r", "")
}
exit 0
