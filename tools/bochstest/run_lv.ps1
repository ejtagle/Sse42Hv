# PRIVATE verification rig for the v18 audit's Low items (LV1-LV15).
#   -Mode Ovmf  : OVMF_v18.fd + flash_lv.fd + lb_lv_<Tag>.bin, until "Run /init"
#   -Mode Clover: clover_lv.img (fresh copy of clover_v18_master.img) + lb_lv_<Tag>.bin
#
# Every path it writes is a private "*_lv_*" / "clover_lv*" one; the shared
# clover_bios.img / clover_*_master.img / OVMF_*.fd / flash_*.fd / bc_*.txt are
# read-only here.  Records wall time, exit code, budget accounting and the check
# counters beside every log.
#
# The Clover rig panics in efi_enter_virtual_mode from commit 7a00efe onwards
# (known-defect baseline, out of scope for this work).  A Clover run is
# therefore judged RELATIVE to that baseline: same panic signature, KAT pass,
# check_CR0 0, gate 0, resets 0.  The summary states that explicitly.
param(
  [Parameter(Mandatory = $true)][ValidateSet("Ovmf", "Clover", "S3")][string]$Mode,
  [string]$Tag = "lv",
  [string]$Lb = "",
  [int]$Seconds = 240,
  [switch]$KeepImage
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
if ($Lb -eq "") { $Lb = "lb_$Tag.bin" }

$rig  = $Mode
$cfg  = Join-Path $b ("bc_lv_" + $Mode.ToLower() + ".txt")
$com1 = Join-Path $b "com1_lv_$($Mode).out"
$com2 = Join-Path $b "com2_lv_$($Mode).out"
$log  = Join-Path $b "bochs_lv_$($Mode).log"
$out  = Join-Path $b "run_lv_$($Mode)_$Tag.out"
$err  = Join-Path $b "run_lv_$($Mode)_$Tag.err"
$env:BX_LOADFILE = Join-Path $b $Lb

foreach ($f in @($com1, $com2, $log, $out, $err)) { Remove-Item $f -ErrorAction SilentlyContinue }

if ($Mode -eq "Clover") {
  if (-not $KeepImage) {
    Copy-Item (Join-Path $b "clover_v18_master.img") (Join-Path $b "clover_lv.img") -Force
  }
  Remove-Item (Join-Path $b "clover_lv.img.lock") -ErrorAction SilentlyContinue
} else {
  Copy-Item (Join-Path $b "flash_v18_master.fd") (Join-Path $b "flash_lv.fd") -Force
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
$timedOut = $false
$s3ScriptAt = 0.0
$s3OffAt = 0.0
while ($true) {
  $el = $sw.Elapsed.TotalSeconds
  if ($el -ge $Seconds) { $timedOut = $true; break }; if ($p.HasExited) { break }
  Start-Sleep -Milliseconds 1000
  $s = (Sz $com1) + (Sz $com2)
  if ($s -ne $lastSize) { $lastSize = $s; $lastGrowth = $el }
  if (Test-Path $com1) {
    $t = Get-Content $com1 -Raw -ErrorAction SilentlyContinue
    if ($t) {
      if ($t.Contains("Run /init")) { $hit = "Run /init"; break }
      if ($t.Contains("Kernel panic")) { $hit = "panic"; break }
      if ($t.Contains("S3BootScriptDone") -and $s3ScriptAt -eq 0.0) { $s3ScriptAt = $el }
    }
  }
  if (Test-Path $com2) {
    $t2 = Get-Content $com2 -Raw -ErrorAction SilentlyContinue
    if ($t2 -and $t2.Contains("S3 entry: BSP VMX off") -and $s3OffAt -eq 0.0) { $s3OffAt = $el }
  }
  if ($Mode -eq "S3") {
    if ($s3ScriptAt -gt 0.0 -and ($el - $s3ScriptAt) -ge 6.0) { $hit = "S3-complete"; break }
    if ($s3OffAt -gt 0.0 -and ($el - $s3OffAt) -ge 25.0) { $hit = "S3-teardown-only"; break }
  }
  if ($el -ge $Seconds) { $timedOut = $true; break }
}
$wall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
if (-not $p.HasExited) { try { $p.Kill() } catch {}; Start-Sleep -Milliseconds 800 }
$p.WaitForExit(5000) | Out-Null
$ec = if ($p.HasExited) { "exit " + $p.ExitCode } else { "killed-after-run" }
$budgetState = if ($timedOut) { "EXHAUSTED-TIMEOUT" } elseif ($hit -ne "") { "marker-stop-within-budget" } else { "process-exited-early" }

foreach ($pair in @(@($com1, "com1_lv_$($Mode)_$Tag.out"), @($com2, "com2_lv_$($Mode)_$Tag.out"),
                    @($log, "bochs_lv_$($Mode)_$Tag.log"))) {
  if (Test-Path $pair[0]) { Copy-Item $pair[0] (Join-Path $b $pair[1]) -Force }
}

function Cnt([string]$Path, [string]$Pattern) {
  if (-not (Test-Path $Path)) { return 0 }
  return @(Select-String -Path $Path -Pattern $Pattern -SimpleMatch -ErrorAction SilentlyContinue).Count
}

$lines = @()
$lines += ("=== {0} {1}: {2:N1}s wall (budget {3}s, budgetState={4}, exited={5}, {6}), hit='{7}', lastOutput={8:N1}s ago, com1={9}B com2={10}B log={11}B" -f `
  $Mode, $Tag, $wall, $Seconds, $budgetState, $p.HasExited, $ec, $hit, ($wall - $lastGrowth), `
  (Sz $com1), (Sz $com2), (Sz $log))
$lines += ("lb={0} sha256={1}" -f $Lb, (Get-FileHash (Join-Path $b $Lb) -Algorithm SHA256).Hash)
$efiPath = Join-Path $b "Sse42HvDxe_$Tag.efi"
$lines += if (Test-Path $efiPath) { ("driver sha256={0}" -f (Get-FileHash $efiPath -Algorithm SHA256).Hash) } else { "driver sha256=(no Sse42HvDxe_$Tag.efi)" }
if ($Mode -eq "Clover") {
  $lines += "Clover gate: relative to known-panicking baseline (efi_enter_virtual_mode panic from 7a00efe, out of scope)"
}

if ($Mode -eq "Clover") {
  $rows = [ordered]@{
    "com1 SELFTEST entry"    = @($com1, "[SELFTEST] entry")
    "com1 timer fired"       = @($com1, "[SELFTEST] timer fired - booting kernel")
    "com1 Run /init"         = @($com1, "Run /init")
    "com1 panic"             = @($com1, "Kernel panic")
    "com1 efi_enter_virt"    = @($com1, "efi_enter_virtual_mode")
    "com1 idle-task panic"   = @($com1, "Attempted to kill the idle task")
    "com1 Brought up"        = @($com1, "smp: Brought up")
    "log resetting"          = @($log, "resetting")
    "log check_CR0"          = @($log, "check_CR0")
    "log gate invalid"       = @($log, "gate descriptor is not valid")
    "com2 KAT PASS"          = @($com2, "KAT] PASS")
    "com2 KAT FAIL"          = @($com2, "KAT] FAIL")
    "com2 VM-entry fail"     = @($com2, "VM-entry failure:")
    "com2 triple fault"      = @($com2, "GUEST TRIPLE FAULT")
    "com2 reset request"     = @($com2, "platform reset")
    "com2 root NMI"          = @($com2, "root NMI:")
  }
} elseif ($Mode -eq "S3") {
  $rows = [ordered]@{
    "com1 Decompressing"     = @($com1, "Decompressing Linux")
    "com1 Run /init"         = @($com1, "Run /init")
    "com1 panic"             = @($com1, "Kernel panic")
    "com1 S3BootScriptDone"  = @($com1, "S3BootScriptDone")
    "com2 KAT PASS"          = @($com2, "KAT] PASS")
    "com2 KAT FAIL"          = @($com2, "KAT] FAIL")
    "com2 S3 ARMED"          = @($com2, "[Sse42Hv] S3 ARMED")
    "com2 S3 test writing"   = @($com2, "S3 test: writing")
    "com2 S3 ENTRY"          = @($com2, "S3 ENTRY: parking")
    "com2 S3 BSP VMX off"    = @($com2, "S3 entry: BSP VMX off")
    "com2 S3 RESUME"         = @($com2, "S3 RESUME: boot-script dispatch")
    "com2 VM-entry fail"     = @($com2, "VM-entry failure:")
    "com2 triple fault"      = @($com2, "GUEST TRIPLE FAULT")
    "com2 reset request"     = @($com2, "platform reset")
  }
} else {
  $rows = [ordered]@{
    "com1 SELFTEST entry"    = @($com1, "[SELFTEST] entry")
    "com1 timer fired"       = @($com1, "[SELFTEST] timer fired - booting kernel")
    "com1 Run /init"         = @($com1, "Run /init")
    "com1 panic"             = @($com1, "Kernel panic")
    "com1 SMP line"          = @($com1, "Booting SMP configuration")
    "com1 Brought up"        = @($com1, "smp: Brought up")
    "com1 1 node 2 CPUs"     = @($com1, "1 node, 2 CPUs")
    "com1 CPU1 failed"       = @($com1, "CPU1 failed to report alive")
    "com1 x2apic enabled"    = @($com1, "x2apic: enabled by BIOS")
    "com1 physical x2apic"   = @($com1, "physical x2apic")
    "com2 KAT PASS"          = @($com2, "KAT] PASS")
    "com2 KAT FAIL"          = @($com2, "KAT] FAIL")
    "com2 KAT summary"       = @($com2, "=== Summary:")
    "com2 x2APIC OK"         = @($com2, "x2APIC self-test OK")
    "com2 S3 ARMED"          = @($com2, "[Sse42Hv] S3 ARMED")
    "com2 2 type-9"          = @($com2, "2 type-9")
    "com2 VM-entry fail"     = @($com2, "VM-entry failure:")
    "com2 triple fault"      = @($com2, "GUEST TRIPLE FAULT")
    "com2 reset request"     = @($com2, "platform reset")
    "com2 root NMI"          = @($com2, "root NMI:")
  }
}
foreach ($k in $rows.Keys) { $lines += ("{0,-26} {1}" -f $k, (Cnt $rows[$k][0] $rows[$k][1])) }
if (Test-Path $com2) {
  $sm = Select-String -Path $com2 -Pattern "Summary: (\d+) passed, (\d+) failed" -ErrorAction SilentlyContinue
  if ($sm) { $lines += ("KAT total: {0} passed, {1} failed" -f $sm[-1].Matches[0].Groups[1].Value, $sm[-1].Matches[0].Groups[2].Value) }
}
if (Test-Path $com1) {
  $lines += ("[com1 tail] " + ((Get-Content $com1 | Select-Object -Last 1) -replace "`r", ""))
  $pm = Select-String -Path $com1 -Pattern "Kernel panic - not syncing: (.+)$" -ErrorAction SilentlyContinue
  if ($pm) { $lines += ("[com1 panic sig] " + $pm[-1].Matches[0].Groups[1].Value.Trim()) }
}
if (Test-Path $com2) { $lines += ("[com2 tail] " + ((Get-Content $com2 | Select-Object -Last 1) -replace "`r", "")) }
$lines | Tee-Object -FilePath (Join-Path $b "run_lv_$($Mode)_$Tag.summary.txt") | Write-Output
exit 0
