# PRIVATE timing probe: same rig as run_r.ps1 -Mode Clover, but it samples the
# guest console once per 200 ms and reports the wall-clock moment at which each
# boot milestone first appears.  Used to tell "the harness timer never fired"
# apart from "the run was cut short before the 5 s fallback could expire".
param(
  [string]$Tag = "probe",
  [int]$Seconds = 130,
  [string]$Lb = "lb_r.bin"
)
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg  = Join-Path $b "bc_r_clover.txt"
$com1 = Join-Path $b "com1_r_clover.out"
$com2 = Join-Path $b "com2_r_clover.out"
$log  = Join-Path $b "bochs_r_clover.log"
$env:BX_LOADFILE = Join-Path $b $Lb

Remove-Item $com1, $com2, $log -ErrorAction SilentlyContinue
Copy-Item (Join-Path $b "clover_r_master.img") (Join-Path $b "clover_r.img") -Force
Remove-Item (Join-Path $b "clover_r.img.lock") -ErrorAction SilentlyContinue

$marks = [ordered]@{
  "SELFTEST entry"   = "[SELFTEST] entry"
  "driver StartImage"= "[SELFTEST] driver StartImage"
  "SELFTEST done"    = "[SELFTEST] done"
  "ReadyToBoot defer"= "[SELFTEST] kernel boot deferred to a timer callback"
  "timer fired"      = "[SELFTEST] timer fired - booting kernel"
  "Linux version"    = "Linux version"
  "Run /init"        = "Run /init"
}
$hitAt = @{}   # marker -> wall seconds
$sw = [Diagnostics.Stopwatch]::StartNew()
$p = Start-Process -FilePath $bochs -ArgumentList @("-q", "-unlock", "-f", $cfg) `
  -PassThru -NoNewWindow -RedirectStandardOutput (Join-Path $b "run_r_Clover_$Tag.out") `
  -RedirectStandardError (Join-Path $b "run_r_Clover_$Tag.err")
$lastLen = 0
while ($sw.Elapsed.TotalSeconds -lt $Seconds -and -not $p.HasExited) {
  Start-Sleep -Milliseconds 200
  if (Test-Path $com1) {
    $t = Get-Content $com1 -Raw -ErrorAction SilentlyContinue
    if ($t) {
      foreach ($k in $marks.Keys) {
        if (-not $hitAt.ContainsKey($k) -and $t.Contains($marks[$k])) { $hitAt[$k] = [Math]::Round($sw.Elapsed.TotalSeconds,1) }
      }
      if ($hitAt.ContainsKey("Run /init")) { break }
    }
  }
}
$wall = [Math]::Round($sw.Elapsed.TotalSeconds,1)
if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force; Start-Sleep -Milliseconds 500 }
$sz1 = if (Test-Path $com1) { (Get-Item $com1).Length } else { 0 }
$sz2 = if (Test-Path $com2) { (Get-Item $com2).Length } else { 0 }
"=== probe {0}: stopped at {1:N1}s wall (cap {2}s), com1={3}B com2={4}B" -f $Tag, $wall, $Seconds, $sz1, $sz2
foreach ($k in $marks.Keys) {
  $v = if ($hitAt.ContainsKey($k)) { "{0,8:N1}s" -f $hitAt[$k] } else { "     -- " }
  "{0,-20} {1}" -f $k, $v
}
if ($hitAt.ContainsKey("SELFTEST done") -and $hitAt.ContainsKey("timer fired")) {
  "done -> timer fired : {0:N1}s wall" -f ($hitAt["timer fired"] - $hitAt["SELFTEST done"])
}
