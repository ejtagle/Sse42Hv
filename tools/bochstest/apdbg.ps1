# Live CPU1 state after the 2-CPU Clover S3 stall, read from the Bochs remote
# debugger, driven by a STATIC COMMAND FILE on stdin (the named-pipe control
# path in this build is unreliable, but stdin is plain fgets()).
#
#   powershell -ExecutionPolicy Bypass -File bochstest\apdbg.ps1
#
# The command file (apdbg_cmds.txt):
#   lb 0xffffffff8102d95d              break at common_startup_64+0x105
#   c  -> cold-boot AP hit;  c -> POST-S3 AP hit (the same RIP, second time)
#   r/sreg/print-stack                  AP state at its last kernel entry
#   lb 0xffffffff81065a0d              break on the BSP's per-tick LAPIC EOI
#   c + cpu 1/r/print-stack x6          CPU1's LIVE RIP/RSP as the BSP ticks on
#
# Bochs is ~30x slower with the debugger, so the run to the S3 resume takes
# several minutes; the script waits, then kills it and keeps both streams.
param(
  [string]$Lb = "lb_merge1.bin",
  [string]$Master = "clover_dbg2.img",
  [string]$Cfg = "bc_apdbg.txt",
  [string]$CmdFile = "apdbg_cmds.txt",
  [int]$MaxSeconds = 1100,
  [int]$IdleSeconds = 90
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$outFile = Join-Path $b "apdbg2.stdout.txt"
$errFile = Join-Path $b "apdbg2.stderr.txt"

Copy-Item (Join-Path $b $Master) (Join-Path $b "clover_apdbg.img") -Force
Remove-Item (Join-Path $b "clover_apdbg.img.lock") -ErrorAction SilentlyContinue
foreach ($f in @("com1_apdbg.out", "com2_apdbg.out", "bochs_apdbg.log", $outFile, $errFile)) {
  Remove-Item (Join-Path $b $f) -ErrorAction SilentlyContinue
}
Remove-Item Env:BX_DBG_REMOTE -ErrorAction SilentlyContinue
$env:BX_LOADFILE = (Join-Path $b $Lb)

$p = Start-Process -FilePath $bochs `
       -ArgumentList @("-q", "-unlock", "-debugger", "-f", "`"$(Join-Path $b $Cfg)`"") `
       -PassThru -NoNewWindow `
       -RedirectStandardInput (Join-Path $b $CmdFile) `
       -RedirectStandardOutput $outFile -RedirectStandardError $errFile
Write-Output "BOCHS_PID=$($p.Id) lb=$Lb master=$Master"

$sw = [Diagnostics.Stopwatch]::StartNew()
$lastLen = 0
$lastGrow = 0.0
while ($true) {
  if ($p.HasExited) { break }
  $el = $sw.Elapsed.TotalSeconds
  if ($el -ge $MaxSeconds) { break }
  Start-Sleep -Milliseconds 2000
  $len = 0
  foreach ($f in @($outFile, $errFile)) {
    if (Test-Path $f) { $len += (Get-Item $f).Length }
  }
  if ($len -ne $lastLen) { $lastLen = $len; $lastGrow = $el }
  if (($el - $lastGrow) -ge $IdleSeconds -and $el -gt 120) { break }
}

$wall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
if (-not $p.HasExited) { try { $p.Kill() } catch {}; Start-Sleep -Milliseconds 800 }
Write-Output ("wall={0}s alive_after={1}" -f $wall, (-not $p.HasExited))

$stdout = if (Test-Path $outFile) { Get-Content $outFile -Raw } else { "" }
$stderr = if (Test-Path $errFile) { Get-Content $errFile -Raw } else { "" }
Write-Output ("stdout={0}B stderr={1}B caught={2}" -f `
  ($stdout.Length), ($stderr.Length), ([regex]::Matches($stdout, 'Caught').Count))
$c1 = Join-Path $b "com1_apdbg.out"
if (Test-Path $c1) {
  Write-Output "---- com1 tail ----"
  (Get-Content $c1 -Tail 10) | ForEach-Object { "  " + ($_ -replace "`r", '') }
}
