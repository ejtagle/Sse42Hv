# PRIVATE Clover S3 verification rig (run_w): clover_w.img, private logs only.
# Records wall time + exit state beside every run and prints the S3 markers.
param(
  [string]$Tag = "w1",
  [int]$Seconds = 220,
  [string]$Lb = "lb_u.bin"
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg  = Join-Path $b "bc_w_clover.txt"
$com1 = Join-Path $b "com1_w_st.out"
$com2 = Join-Path $b "com2_w_st.out"
$log  = Join-Path $b "bochs_w_st.log"
$img  = Join-Path $b "clover_w.img"
$out  = Join-Path $b "run_w_Clover_$Tag.out"
$err  = Join-Path $b "run_w_Clover_$Tag.err"
$env:BX_LOADFILE = Join-Path $b $Lb

foreach ($f in @($com1, $com2, $log, $out, $err)) { Remove-Item $f -ErrorAction SilentlyContinue }
Remove-Item (Join-Path $b "clover_w.img.lock") -ErrorAction SilentlyContinue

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
  if ($el -ge $Seconds -or $p.HasExited) { break }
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
$ec = if ($p.HasExited) { "exit " + $p.ExitCode } else { "killed-after-run" }
$budgetState = if ($timedOut) { "EXHAUSTED-TIMEOUT" } elseif ($hit -ne "") { "marker-stop-within-budget" } else { "process-exited-early" }

foreach ($pair in @(@($com1, "com1_w_Clover_$Tag.out"), @($com2, "com2_w_Clover_$Tag.out"), @($log, "bochs_w_Clover_$Tag.log"))) {
  if (Test-Path $pair[0]) { Copy-Item $pair[0] (Join-Path $b $pair[1]) -Force }
}

function Cnt([string]$Path, [string]$Pattern) {
  if (-not (Test-Path $Path)) { return 0 }
  return @(Select-String -Path $Path -Pattern $Pattern -SimpleMatch -ErrorAction SilentlyContinue).Count
}

$line = "=== Clover S3 {0}: {1:N1}s wall (budget {2}s, budgetState={3}, exited={4}, {5}), hit='{6}', com1={7}B com2={8}B log={9}B" -f `
  $Tag, $wall, $Seconds, $budgetState, $p.HasExited, $ec, $hit, (Sz $com1), (Sz $com2), (Sz $log)
$line
$line | Set-Content $out
"boot7 sha256={0}" -f (Get-FileHash (Join-Path $root "tmp\clover_s3_boot7") -Algorithm SHA256).Hash
"image sha256={0}" -f (Get-FileHash $img -Algorithm SHA256).Hash
if (Test-Path $err) { "stderr: " + (Get-Content $err | Select-Object -First 2) }

"--- markers ---"
$rows = [ordered]@{
  "com2 S3 unconditional arm" = @($com2, "S3: unconditional arm (no S3 build switch exists)")
  "com2 S3 ARMED"        = @($com2, "S3 ARMED: dispatch hook registered")
  "com2 ACPI ARMED"      = @($com2, "ACPI S3 policy: ARMED")
  "com2 S3 NOT FOUND"    = @($com2, "no EFI_S3_SAVE_STATE_PROTOCOL")
  "com2 KAT PASS"        = @($com2, "KAT] PASS")
  "com2 KAT FAIL"        = @($com2, "KAT] FAIL")
  "com1 SELFTEST entry"  = @($com1, "[SELFTEST] entry")
  "com1 Run /init"       = @($com1, "Run /init")
  "com1 panic"           = @($com1, "Kernel panic")
  "log check_CR0"        = @($log, "check_CR0")
  "log resetting"        = @($log, "resetting")
  "log gate flood"       = @($log, "gate descriptor is not valid")
  "com2 VM-entry fail"   = @($com2, "VM-entry failure:")
  "com2 triple fault"    = @($com2, "GUEST TRIPLE FAULT")
}
foreach ($k in $rows.Keys) { "{0,-24} {1}" -f $k, (Cnt $rows[$k][0] $rows[$k][1]) }
if (Test-Path $com1) { "[com1 tail] " + ((Get-Content $com1 | Select-Object -Last 1) -replace "`r", "") }
if (Test-Path $com2) { "[com2 tail] " + ((Get-Content $com2 | Select-Object -Last 1) -replace "`r", "") }
exit 0
