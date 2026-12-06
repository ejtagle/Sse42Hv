# PRIVATE rig for the Clover EFI runtime-map investigation.
#   -Mode Clover: clover_rm.img (fresh copy of clover_v18_master.img) + lb_rm_<Tag>.bin
#   -Mode Ovmf  : OVMF_v18.fd + flash_rm.fd + lb_rm_<Tag>.bin
# Every path is private ("_rm_"); shared masters/configs are read-only here.
param(
  [Parameter(Mandatory = $true)][ValidateSet("Ovmf", "Clover")][string]$Mode,
  [string]$Tag = "rm",
  [string]$Lb = "",
  [int]$Seconds = 240
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
if ($Lb -eq "") { $Lb = "lb_$Tag.bin" }

$cfg  = Join-Path $b ("bc_rm_" + $Mode.ToLower() + ".txt")
$com1 = Join-Path $b "com1_rm_$($Mode).out"
$com2 = Join-Path $b "com2_rm_$($Mode).out"
$log  = Join-Path $b "bochs_rm_$($Mode).log"
$env:BX_LOADFILE = Join-Path $b $Lb

foreach ($f in @($com1, $com2, $log)) { Remove-Item $f -ErrorAction SilentlyContinue }

if ($Mode -eq "Clover") {
  Copy-Item (Join-Path $b "clover_v18_master.img") (Join-Path $b "clover_rm.img") -Force
  Remove-Item (Join-Path $b "clover_rm.img.lock") -ErrorAction SilentlyContinue
} else {
  Copy-Item (Join-Path $b "flash_v18_master.fd") (Join-Path $b "flash_rm.fd") -Force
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
while ($true) {
  $el = $sw.Elapsed.TotalSeconds
  if ($el -ge $Seconds) { $timedOut = $true; break }
  if ($p.HasExited) { break }
  Start-Sleep -Milliseconds 1000
  $s = (Sz $com1) + (Sz $com2)
  if ($s -ne $lastSize) { $lastSize = $s; $lastGrowth = $el }
  if (Test-Path $com1) {
    $t = Get-Content $com1 -Raw -ErrorAction SilentlyContinue
    if ($t) {
      if ($t.Contains("Run /init")) { $hit = "Run /init"; break }
      if ($t.Contains("Kernel panic")) { $hit = "panic"; break }
    }
  }
}
$wall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
if (-not $p.HasExited) { try { $p.Kill() } catch {}; Start-Sleep -Milliseconds 800 }
$p.WaitForExit(5000) | Out-Null
$ec = if ($p.HasExited) { "" + $p.ExitCode } else { "killed-after-run" }
$budgetState = if ($timedOut) { "EXHAUSTED-TIMEOUT" } elseif ($hit -ne "") { "marker-stop-within-budget" } else { "process-exited-early" }

foreach ($pair in @(@($com1, "com1_rm_$($Mode)_$Tag.out"), @($com2, "com2_rm_$($Mode)_$Tag.out"),
                    @($log, "bochs_rm_$($Mode)_$Tag.log"))) {
  if (Test-Path $pair[0]) { Copy-Item $pair[0] (Join-Path $b $pair[1]) -Force }
}

function Cnt([string]$Path, [string]$Pattern) {
  if (-not (Test-Path $Path)) { return 0 }
  return @(Select-String -Path $Path -Pattern $Pattern -SimpleMatch -ErrorAction SilentlyContinue).Count
}

$lines = @()
$lines += ("=== {0} {1}: {2:N1}s wall (budget {3}s, {4}, exited={5}, exit {6}), hit='{7}', lastOutput={8:N1}s ago, com1={9}B com2={10}B log={11}B" -f `
  $Mode, $Tag, $wall, $Seconds, $budgetState, $p.HasExited, $ec, $hit, ($wall - $lastGrowth), `
  (Sz $com1), (Sz $com2), (Sz $log))
$lines += ("lb={0} sha256={1}" -f $Lb, (Get-FileHash (Join-Path $b $Lb) -Algorithm SHA256).Hash)
$efiPath = Join-Path $b "Sse42HvDxe_$Tag.efi"
$lines += if (Test-Path $efiPath) { ("driver {0} sha256={1}" -f (Split-Path $efiPath -Leaf), (Get-FileHash $efiPath -Algorithm SHA256).Hash) } else { "driver sha256=(none)" }
$rows = [ordered]@{
  "com1 SELFTEST entry"  = @($com1, "[SELFTEST] entry")
  "com1 timer fired"     = @($com1, "[SELFTEST] timer fired - booting kernel")
  "com1 Run /init"       = @($com1, "Run /init")
  "com1 panic"           = @($com1, "Kernel panic")
  "com1 efi_enter_virt"  = @($com1, "efi_enter_virtual_mode")
  "com1 Brought up"      = @($com1, "smp: Brought up")
  "com1 1 node 2 CPUs"   = @($com1, "1 node, 2 CPUs")
  "com2 KAT PASS"        = @($com2, "KAT] PASS")
  "com2 KAT FAIL"        = @($com2, "KAT] FAIL")
  "com2 VM-entry fail"   = @($com2, "VM-entry failure:")
  "com2 triple fault"    = @($com2, "GUEST TRIPLE FAULT")
  "com2 reset request"   = @($com2, "platform reset")
  "com2 MAP ENTRY"       = @($com2, "MAP[ENTRY]")
  "com2 MAP EBS"         = @($com2, "MAP[EBS]")
}
foreach ($k in $rows.Keys) { $lines += ("{0,-24} {1}" -f $k, (Cnt $rows[$k][0] $rows[$k][1])) }
if (Test-Path $com2) {
  $sm = Select-String -Path $com2 -Pattern "Summary: (\d+) passed, (\d+) failed" -ErrorAction SilentlyContinue
  if ($sm) { $lines += ("KAT total: {0} passed, {1} failed" -f $sm[-1].Matches[0].Groups[1].Value, $sm[-1].Matches[0].Groups[2].Value) }
}
if (Test-Path $com1) {
  $lines += ("[com1 tail] " + ((Get-Content $com1 | Select-Object -Last 1) -replace "`r", ""))
}
$lines | Tee-Object -FilePath (Join-Path $b "run_rm_$($Mode)_$Tag.summary.txt") | Write-Output
exit 0
