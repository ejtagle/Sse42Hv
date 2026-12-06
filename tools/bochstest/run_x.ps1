# PRIVATE verification rig for the PM1a_CNT deferral fix (run_x).
#   -Mode Ovmf   : private OVMF_x.fd + flash_x.fd + lb_x.bin, wait for "Run /init"
#   -Mode S3     : same firmware, lb_x_s3.bin (test build with the S3 trigger),
#                  runs until the S3 resume boot script completes (or panic/budget)
#   -Mode Clover : private clover_x.img (fresh copy of clover_x_master.img)
# Every file it touches is a private "*_x*" copy; the shared rig files
# (OVMF_st.fd, flash_st.fd, clover_bios.img, bc_*.txt) are never written.
# Records wall time + exit code beside every log (run_x_<Mode>_<Tag>.meta.txt).
param(
  [Parameter(Mandatory = $true)][ValidateSet("Ovmf", "S3", "Clover")][string]$Mode,
  [string]$Tag = "x1",
  [int]$Seconds = 0,
  [string]$Lb = "lb_x.bin",
  [string]$Efi = "Sse42HvDxe_base_x.efi"
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg  = Join-Path $b $(if ($Mode -eq "Clover") { "bc_x_clover.txt" } else { "bc_x_ovmf.txt" })
$com1 = Join-Path $b "com1_x_st.out"
$com2 = Join-Path $b "com2_x_st.out"
$log  = Join-Path $b "bochs_x_st.log"
$img  = Join-Path $b "clover_x.img"
$out  = Join-Path $b "run_x_${Mode}_$Tag.out"
$err  = Join-Path $b "run_x_${Mode}_$Tag.err"
$meta = Join-Path $b "run_x_${Mode}_$Tag.meta.txt"
$env:BX_LOADFILE = Join-Path $b $Lb

if ($Seconds -le 0) { $Seconds = if ($Mode -eq "S3") { 240 } else { 200 } }
foreach ($f in @($com1, $com2, $log, $out, $err, $meta)) { Remove-Item $f -ErrorAction SilentlyContinue }

if ($Mode -eq "Clover") {
  Copy-Item (Join-Path $b "clover_x_master.img") $img -Force
  Remove-Item (Join-Path $b "clover_x.img.lock") -ErrorAction SilentlyContinue
} else {
  Copy-Item (Join-Path $b "flash_x_master.fd") (Join-Path $b "flash_x.fd") -Force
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
$smpSeen = $false
$s3ScriptAt = 0.0
$s3OffAt = 0.0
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
      if ($t.Contains("S3BootScriptDone") -and $s3ScriptAt -eq 0.0) { $s3ScriptAt = $el }
    }
  }
  if (Test-Path $com2) {
    $t2 = Get-Content $com2 -Raw -ErrorAction SilentlyContinue
    if ($t2 -and $t2.Contains("S3 entry: BSP VMX off") -and $s3OffAt -eq 0.0) { $s3OffAt = $el }
  }
  if ($Mode -eq "S3") {
    #
    # The S3 cycle is complete once the resume boot script has run; give the
    # resumed guest a few seconds, then stop.  If the teardown happened but no
    # boot script ever reports, stop 20 s after the teardown so a broken
    # resume still gets a bounded run.
    #
    if ($s3ScriptAt -gt 0.0 -and ($el - $s3ScriptAt) -ge 6.0) { $hit = "S3-complete"; break }
    if ($s3OffAt -gt 0.0 -and ($el - $s3OffAt) -ge 20.0) { $hit = "S3-teardown-only"; break }
  }
  if ($smpSeen -and ($el - $lastGrowth) -ge 90.0) { $hit = "stalled"; $stalledAt = $el; break }
  if ($el -ge $Seconds) { $timedOut = $true; break }
}
$wall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
if (-not $p.HasExited) { try { $p.Kill() } catch {}; Start-Sleep -Milliseconds 800 }
$p.WaitForExit(5000) | Out-Null
$ec = if ($p.HasExited) { "exit " + $p.ExitCode } else { "killed-after-run" }
$budgetState = if ($timedOut) { "EXHAUSTED-TIMEOUT" } elseif ($hit -ne "") { "marker-stop-within-budget" } else { "process-exited-early" }

# archive this run's artifacts under the tag
foreach ($pair in @(@($com1, "com1_x_$($Mode)_$Tag.out"), @($com2, "com2_x_$($Mode)_$Tag.out"),
                    @($log, "bochs_x_$($Mode)_$Tag.log"))) {
  if (Test-Path $pair[0]) { Copy-Item $pair[0] (Join-Path $b $pair[1]) -Force }
}

$lbSha  = (Get-FileHash (Join-Path $b $Lb) -Algorithm SHA256).Hash
$efiSha = if (Test-Path (Join-Path $b $Efi)) { (Get-FileHash (Join-Path $b $Efi) -Algorithm SHA256).Hash } else { "missing" }

function Cnt([string]$Path, [string]$Pattern) {
  if (-not (Test-Path $Path)) { return 0 }
  return @(Select-String -Path $Path -Pattern $Pattern -SimpleMatch -ErrorAction SilentlyContinue).Count
}

$line = "=== {0} {1}: {2:N1}s wall (budget {3}s, budgetState={4}, exited={5}, {6}), hit='{7}', stallAt={8:N1}, com1={9}B com2={10}B log={11}B" -f `
  $Mode, $Tag, $wall, $Seconds, $budgetState, $p.HasExited, $ec, $hit, $stalledAt, `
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
  "com1        = com1_x_${Mode}_$Tag.out",
  "com2        = com2_x_${Mode}_$Tag.out",
  "bochs_log   = bochs_x_${Mode}_$Tag.log"
) | Set-Content $meta
"lb={0} sha256={1}" -f $Lb, $lbSha
"efi={0} sha256={1}" -f $Efi, $efiSha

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
    "com2 KAT PASS"         = @($com2, "KAT] PASS")
    "com2 KAT FAIL"         = @($com2, "KAT] FAIL")
    "com2 x2APIC OK"        = @($com2, "x2APIC self-test OK")
    "com2 S3 ARMED"         = @($com2, "[Sse42Hv] S3 ARMED")
    "com2 ACPI deferred"    = @($com2, "ACPI sleep scan deferred to ReadyToBoot")
    "com2 ACPI re-armed"    = @($com2, "ACPI late scan re-armed PM1a_CNT trap port")
    "com2 ACPI policy ARM"  = @($com2, "ACPI S3 policy: ARMED")
    "com2 VM-entry fail"    = @($com2, "VM-entry failure:")
    "com2 triple fault"     = @($com2, "GUEST TRIPLE FAULT")
    "com2 reset request"    = @($com2, "platform reset")
  }
} elseif ($Mode -eq "S3") {
  $rows = [ordered]@{
    "com2 S3 ARMED"         = @($com2, "[Sse42Hv] S3 ARMED")
    "com2 ACPI re-armed"    = @($com2, "ACPI late scan re-armed PM1a_CNT trap port")
    "com2 ACPI rearm 0x604" = @($com2, "0x604 -> 0xB004")
    "com2 S3 test FADT"     = @($com2, "S3 test: FADT=")
    "com2 S3 test PM1a"     = @($com2, "PM1a=0x")
    "com2 S3 test writing"  = @($com2, "S3 test: writing")
    "com2 S3 test returned" = @($com2, "PM1a_CNT write returned without suspending")
    "com2 S3 ENTRY"         = @($com2, "S3 ENTRY: parking")
    "com2 S3 entry parked"  = @($com2, "S3 entry: 1/1 AP(s) parked")
    "com2 S3 BSP VMX off"   = @($com2, "S3 entry: BSP VMX off")
    "com2 S3 RESUME"        = @($com2, "S3 RESUME: boot-script dispatch")
    "com2 S3 resume parked" = @($com2, "S3 resume: 1/1 AP(s) parked")
    "com2 BSP re-launched"  = @($com2, "BSP re-launched into VMX non-root")
    "com1 S3BootScriptDone" = @($com1, "S3BootScriptDone")
    "com1 Run /init"        = @($com1, "Run /init")
    "log ACPI suspend"      = @($log, "suspend to ram")
    "com2 KAT PASS"         = @($com2, "KAT] PASS")
    "com2 KAT FAIL"         = @($com2, "KAT] FAIL")
    "com2 VM-entry fail"    = @($com2, "VM-entry failure:")
    "com2 triple fault"     = @($com2, "GUEST TRIPLE FAULT")
    "com2 reset request"    = @($com2, "platform reset")
  }
} else {
  $rows = [ordered]@{
    "com1 SELFTEST entry"   = @($com1, "[SELFTEST] entry")
    "com1 timer fired"      = @($com1, "[SELFTEST] timer fired - booting kernel")
    "com1 Decompressing"    = @($com1, "Decompressing Linux")
    "com1 Run /init"        = @($com1, "Run /init")
    "com1 panic"            = @($com1, "Kernel panic")
    "com1 Brought up"       = @($com1, "smp: Brought up")
    "com1 CPU1 failed"      = @($com1, "CPU1 failed to report alive")
    "log resetting"         = @($log, "resetting")
    "log check_CR0"         = @($log, "check_CR0")
    "log gate flood"        = @($log, "gate descriptor is not valid")
    "com2 KAT PASS"         = @($com2, "KAT] PASS")
    "com2 KAT FAIL"         = @($com2, "KAT] FAIL")
    "com2 VM-entry fail"    = @($com2, "VM-entry failure:")
    "com2 triple fault"     = @($com2, "GUEST TRIPLE FAULT")
    "com2 reset request"    = @($com2, "platform reset")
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
