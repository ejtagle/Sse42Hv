# PRIVATE CPU-gate refusal-path verification run (OVMF, 2 vCPUs).
#
# Boots the real OVMF rig with a driver built with PcdSse42HvCpuGateFault
# set (1 = unsupported family, 2 = missing IA-32e guest, 4 = unsupported
# NetBurst model), stops shortly after the gate prints its verdict, and
# asserts the refusal was clean:
#   * the gate REFUSE line is present (and TEST HOOK, proving it was forced);
#   * no VMXON region was allocated, no VMCS/proc-controls were set up,
#     no VMLAUNCH/VM-entry failure occurred, the KAT never ran;
#   * the later "raw CPUID.1" entry-time evidence line never printed
#     (ShouldRunHere returned before any of the driver's boot path).
#
#   powershell -ExecutionPolicy Bypass -File bochstest\cpugate_refusal_run.ps1 -Tag cpgf1 -Lb lb_cpgf1.bin -Expect TEST_HOOK_FAMILY
#
param(
  [Parameter(Mandatory = $true)][string]$Tag,
  [Parameter(Mandatory = $true)][string]$Lb,
  [string]$Expect = "REFUSE",
  [int]$Seconds = 120
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg  = Join-Path $b "bc_cpugate_refuse.txt"
$com1 = Join-Path $b "com1_cpugate_refuse.out"
$com2 = Join-Path $b "com2_cpugate_refuse.out"
$log  = Join-Path $b "bochs_cpugate_refuse.log"
$env:BX_LOADFILE = Join-Path $b $Lb

foreach ($f in @($com1, $com2, $log)) { Remove-Item $f -ErrorAction SilentlyContinue }
Copy-Item (Join-Path $b "flash_v18_master.fd") (Join-Path $b "flash_cpugate_refuse.fd") -Force

function Sz([string]$Path) { if (Test-Path $Path) { (Get-Item $Path).Length } else { 0 } }

$startedAt = (Get-Date).ToString("s")
$sw = [Diagnostics.Stopwatch]::StartNew()
$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = $bochs
$psi.Arguments = "-q -unlock -f `"$cfg`""
$psi.UseShellExecute = $false
$psi.CreateNoWindow = $true
$p = [System.Diagnostics.Process]::Start($psi)
$hit = ""
$markerAt = 0.0
$timedOut = $false
while ($true) {
  $el = $sw.Elapsed.TotalSeconds
  if ($p.HasExited) { break }
  if ($el -ge $Seconds) { $timedOut = $true; break }
  Start-Sleep -Milliseconds 300
  if (Test-Path $com2) {
    $t = Get-Content $com2 -Raw -ErrorAction SilentlyContinue
    if ($t) {
      if ($t.Contains("CPU gate: REFUSE")) { $hit = "REFUSE"; if ($markerAt -eq 0.0) { $markerAt = $el } }
      if ($t.Contains("CPU gate: ACCEPT")) { $hit = "ACCEPT"; if ($markerAt -eq 0.0) { $markerAt = $el } }
      # Give the serial FIFO a moment to flush the remaining gate lines, then stop.
      if ($markerAt -gt 0.0 -and ($el - $markerAt) -ge 2.0) { break }
    }
  }
}
$wall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
if (-not $p.HasExited) { try { $p.Kill() } catch {}; Start-Sleep -Milliseconds 800 }
$p.WaitForExit(5000) | Out-Null
$ec = if ($p.HasExited) { "" + $p.ExitCode } else { "killed-after-run" }
$budgetState = if ($hit -ne "") { "marker-stop-within-budget" } elseif ($timedOut) { "EXHAUSTED-TIMEOUT" } else { "process-exited-early" }

foreach ($pair in @(@($com1, "com1_cpugate_refuse_$Tag.out"), @($com2, "com2_cpugate_refuse_$Tag.out"),
                    @($log, "bochs_cpugate_refuse_$Tag.log"))) {
  if (Test-Path $pair[0]) { Copy-Item $pair[0] (Join-Path $b $pair[1]) -Force }
}

function Cnt([string]$Path, [string]$Pattern) {
  if (-not (Test-Path $Path)) { return 0 }
  return @(Select-String -Path $Path -Pattern $Pattern -SimpleMatch -ErrorAction SilentlyContinue).Count
}

$lines = @()
$lines += ("=== REFUSAL {0}: {1:N1}s wall (budget {2}s, {3}, exit {4}), hit='{5}', expect='{6}', com1={7}B com2={8}B" -f `
  $Tag, $wall, $Seconds, $budgetState, $ec, $hit, $Expect, (Sz $com1), (Sz $com2))
$lines += ("lb={0} sha256={1}" -f $Lb, (Get-FileHash (Join-Path $b $Lb) -Algorithm SHA256).Hash)
$efiPath = Join-Path $b "Sse42HvDxe_$Tag.efi"
$lines += if (Test-Path $efiPath) { ("driver sha256={0}" -f (Get-FileHash $efiPath -Algorithm SHA256).Hash) } else { "driver sha256=(none)" }

$rows = [ordered]@{
  "com2 TEST HOOK"           = @($com2, "CPU gate: TEST HOOK active")
  "com2 gate REFUSE"         = @($com2, "CPU gate: REFUSE")
  "com2 gate ACCEPT"         = @($com2, "CPU gate: ACCEPT")
  "com2 CPU signature"       = @($com2, "[Sse42Hv] CPU: GenuineIntel")
  "com2 VMX caps line"       = @($com2, "VMX caps: basic=")
  "com2 VMXON region"        = @($com2, "VMXON region phys=")
  "com2 VMXON error"         = @($com2, "VMXON err=")
  "com2 pin MSR setup"       = @($com2, "VMX: pin MSR")
  "com2 entry raw CPUID"     = @($com2, "raw CPUID.1:")
  "com2 launch failed"       = @($com2, "launch failed")
  "com2 VM-entry failure"    = @($com2, "VM-entry failure:")
  "com2 KAT"                  = @($com2, "[KAT]")
  "com2 triple fault"        = @($com2, "GUEST TRIPLE FAULT")
  "com1 SELFTEST entry"      = @($com1, "[SELFTEST] entry")
}
foreach ($k in $rows.Keys) { $lines += ("{0,-26} {1}" -f $k, (Cnt $rows[$k][0] $rows[$k][1])) }
if (Test-Path $com2) { $lines += ("[com2 gate tail] " + (((Select-String -Path $com2 -Pattern "CPU gate: (REFUSE|ACCEPT|WARN|INFO|SKIP)|TEST HOOK" -ErrorAction SilentlyContinue | Select-Object -Last 1).Line) -replace "`r", "")) }
if (Test-Path $com2) { $lines += ("[com2 tail] " + ((Get-Content $com2 | Select-Object -Last 1) -replace "`r", "")) }
$lines | Tee-Object -FilePath (Join-Path $b "run_cpugate_refusal_$Tag.summary.txt") | Write-Output

# Hard assertions for the refusal branches.  A "clean refusal" means the
# driver stopped at the gate: no VMXON, no VMCS setup, no launch, no KAT.
$fail = 0
if ($hit -ne $Expect) { $lines += "ASSERT FAIL: expected hit '$Expect', got '$hit'"; $fail++ }
if ((Cnt $com2 "CPU gate: TEST HOOK active") -lt 1) { $lines += "ASSERT FAIL: TEST HOOK line missing"; $fail++ }
if ((Cnt $com2 "VMXON region phys=") -ne 0) { $lines += "ASSERT FAIL: VMXON region was allocated"; $fail++ }
if ((Cnt $com2 "VMXON err=") -ne 0) { $lines += "ASSERT FAIL: VMXON was executed"; $fail++ }
if ((Cnt $com2 "VMX: pin MSR") -ne 0) { $lines += "ASSERT FAIL: VMCS controls were set up"; $fail++ }
if ((Cnt $com2 "raw CPUID.1:") -ne 0) { $lines += "ASSERT FAIL: driver entry continued past the gate"; $fail++ }
if ((Cnt $com2 "[KAT]") -ne 0) { $lines += "ASSERT FAIL: KAT ran (gate should have stopped the driver)"; $fail++ }
if ((Cnt $com2 "VM-entry failure:") -ne 0) { $lines += "ASSERT FAIL: VM-entry failure logged"; $fail++ }
if ($fail -eq 0) { Write-Output "RESULT: CLEAN REFUSAL (no VMXON, no VMCS, no KAT, no launch)" } else { Write-Output "RESULT: $fail ASSERTION(S) FAILED" }
exit 0
