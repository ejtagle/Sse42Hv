# PRIVATE M1 experiment rig (run_m1.ps1).
#
# Runs the private OVMF_z.fd with the M1 test driver (lb_m1.bin) and the
# private bc_m1_ovmf*.txt configs.  Never touches shared images/configs.
#
#   normal run   : powershell -File bochstest\run_m1.ps1 -Tag m1a
#   debugger run : powershell -File bochstest\run_m1.ps1 -Tag m1b -Debugger
#
# The debugger run queues "watch write 0x200000 / c / xp /1wx 0x200000 / q" on
# Bochs' stdin: the write watchpoint fires when the wake stub stores the magic,
# the debugger then dumps the physical page and exits.
#
# Records wall time + exit code beside every log.
param(
  [string]$Tag = "m1a",
  [int]$Seconds = 120,
  [switch]$Debugger,
  [string]$Watch = "0x200000",
  [string]$Facs = "",
  [int]$Settle = 6
)

$root  = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b     = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$isDbg = $Debugger.IsPresent
$suffix = if ($isDbg) { "m1dbg" } else { "m1" }
$cfg   = Join-Path $b ("bc_m1_ovmf" + $(if ($isDbg) { "_dbg" } else { "" }) + ".txt")
$com1  = Join-Path $b ("com1_" + $suffix + "_Ovmf.out")
$com2  = Join-Path $b ("com2_" + $suffix + "_Ovmf.out")
$log   = Join-Path $b ("bochs_" + $suffix + "_Ovmf.log")
$flash = Join-Path $b ("flash_" + $suffix + ".fd")
$dbgOut = Join-Path $b ("dbg_" + $suffix + ".out.txt")
$dbgIn  = Join-Path $b ("dbg_" + $suffix + ".cmds.txt")
$out   = Join-Path $b ("run_m1_$Tag.out")
$meta  = Join-Path $b ("run_m1_$Tag.meta.txt")
$env:BX_LOADFILE = Join-Path $b "lb_m1.bin"

foreach ($f in @($com1, $com2, $log, $out, $meta, $dbgOut, $flash)) {
  Remove-Item $f -ErrorAction SilentlyContinue
}
Remove-Item ($flash + ".lock") -ErrorAction SilentlyContinue
Copy-Item (Join-Path $b "flash_z_master.fd") $flash -Force

$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = $bochs
$psi.Arguments = "-q -unlock -f `"$cfg`"" + $(if ($isDbg) { " -debugger" } else { "" })
$psi.UseShellExecute = $false
$psi.CreateNoWindow = $true
$psi.RedirectStandardOutput = $true
$psi.RedirectStandardError = $true
if ($isDbg) {
  $psi.RedirectStandardInput = $true
  $cmds = @("watch write $Watch", "c")
  if ($Facs -ne "") {
    $cmds += "xp /1wx $Facs+0x0C"
    $cmds += "xp /1wx $Facs+0x18"
  }
  $cmds += "xp /1wx $Watch"
  $cmds += "q"
  $cmds | Set-Content $dbgIn
}

$sw = [Diagnostics.Stopwatch]::StartNew()
$p = [System.Diagnostics.Process]::Start($psi)
if ($isDbg) {
  $p.StandardInput.Write((Get-Content $dbgIn -Raw))
  $p.StandardInput.Flush()
}
$outTask = $p.StandardOutput.ReadToEndAsync()
$errTask = $p.StandardError.ReadToEndAsync()

$hit = ""
$settleUntil = -1.0
$timedOut = $false
while ($true) {
  $el = $sw.Elapsed.TotalSeconds
  if ($p.HasExited) { break }
  if ($el -ge $Seconds) { $timedOut = $true; break }
  Start-Sleep -Milliseconds 500
  if ($settleUntil -gt 0) {
    if ($el -ge $settleUntil) { break }
    continue
  }
  if (Test-Path $com1) {
    $t = Get-Content $com1 -Raw -ErrorAction SilentlyContinue
    if ($t -and $t.Contains("S3WK")) {
      $hit = "S3WK"
      $settleUntil = $el + $Settle
    }
  }
}
$wall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
$killed = $false
if (-not $p.HasExited) {
  try { $p.Kill() } catch {}
  $killed = $true
  Start-Sleep -Milliseconds 800
}
$p.WaitForExit(5000) | Out-Null
$ec = if ($p.HasExited) { "exit " + $p.ExitCode } else { "no-exit" }
$budgetState = if ($killed -and $timedOut) { "EXHAUSTED-TIMEOUT" } elseif ($killed) { "marker-stop-within-budget" } else { "process-exited-early" }

try { $stdout = $outTask.Result } catch { $stdout = "" }
try { $stderr = $errTask.Result } catch { $stderr = "" }
if ($isDbg) {
  "=== bochs debugger stdout ===" | Set-Content $dbgOut
  $stdout | Add-Content $dbgOut
  "=== bochs debugger stderr ===" | Add-Content $dbgOut
  $stderr | Add-Content $dbgOut
}

function Sz([string]$Path) { if (Test-Path $Path) { (Get-Item $Path).Length } else { 0 } }
function Cnt([string]$Path, [string]$Pattern) {
  if (-not (Test-Path $Path)) { return 0 }
  return @(Select-String -Path $Path -Pattern $Pattern -SimpleMatch -ErrorAction SilentlyContinue).Count
}
function CNt([string]$Path, [string]$Pattern) {
  if (-not (Test-Path $Path)) { return 0 }
  return @(Select-String -Path $Path -Pattern $Pattern -ErrorAction SilentlyContinue).Count
}

$line = "=== Ovmf $Tag (debugger=$isDbg): {0:N1}s wall (budget {1}s, budgetState={2}, killed={3}, {4}), hit='{5}', com1={6}B com2={7}B log={8}B" -f `
  $wall, $Seconds, $budgetState, $killed, $ec, $hit, (Sz $com1), (Sz $com2), (Sz $log)
$line | Set-Content $out
$line
$dbgName = if ($isDbg) { "dbg_${suffix}.out.txt" } else { "" }
@(
  "mode        = Ovmf",
  "tag         = $Tag",
  "debugger    = $isDbg",
  "wall_s      = $wall",
  "exit        = $ec",
  "killed      = $killed",
  "budgetState = $budgetState",
  "hit         = $hit",
  "loadfile    = lb_m1.bin",
  "lb_sha256   = $((Get-FileHash (Join-Path $b 'lb_m1.bin') -Algorithm SHA256).Hash)",
  "efi         = Sse42HvDxe_m1.efi",
  "efi_sha256  = $((Get-FileHash (Join-Path $b 'Sse42HvDxe_m1.efi') -Algorithm SHA256).Hash)",
  "com1        = com1_${suffix}_Ovmf.out",
  "com1_bytes  = $(Sz $com1)",
  "com2        = com2_${suffix}_Ovmf.out",
  "com2_bytes  = $(Sz $com2)",
  "bochs_log   = bochs_${suffix}_Ovmf.log",
  "log_bytes   = $(Sz $log)",
  "dbg_out     = $dbgName"
) | Set-Content $meta

$rows = [ordered]@{
  "com1 S3WK"             = (CNt $com1 "S3WK")
  "com1 S3WKM"            = (CNt $com1 "S3WKM")
  "com1 S3WKB"            = (CNt $com1 "S3WKB")
  "com2 S3 M1"            = (CNt $com2 "S3 M1:")
  "com2 S3 entry lower"   = (CNt $com2 "S3 entry:")
  "com2 S3 ENTRY upper"   = (CNt $com2 "S3 ENTRY:")
  "com2 S3 test"          = (CNt $com2 "S3 test:")
  "com2 S3 ARMED"         = (CNt $com2 "S3 ARMED")
  "log cpu reset S3"      = (CNt $log "cpu reset: S3 resume")
  "log suspend to ram"    = (CNt $log "suspend to ram")
  "log resetting"         = (CNt $log "resetting")
  "log booting from"      = (CNt $log "Booting from")
  "com1 Decompressing"    = (CNt $com1 "Decompressing Linux")
  "com1 Run /init"        = (CNt $com1 "Run /init")
}
foreach ($k in $rows.Keys) { "{0,-22} {1}" -f $k, $rows[$k] }
if ($isDbg -and (Test-Path $dbgOut)) {
  $xp = Select-String -Path $dbgOut -Pattern '0x0000000000200000|0x200000' -ErrorAction SilentlyContinue | Select-Object -First 3 | ForEach-Object { $_.Line }
  foreach ($l in $xp) { "[dbg] " + $l }
}
if (Test-Path $com1) {
  "[com1 tail] " + ((Get-Content $com1 | Select-Object -Last 1) -replace "`r", "")
}
if (Test-Path $com2) {
  "[com2 tail] " + ((Get-Content $com2 | Select-Object -Last 1) -replace "`r", "")
}
exit 0
