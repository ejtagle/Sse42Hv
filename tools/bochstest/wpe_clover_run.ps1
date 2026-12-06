# PRIVATE Clover runner for the winpe-boot Linux acceptance run.
# Uses only clover_wl.img / com*_wl_Clover.out / bochs_wl_Clover.log (bc_wl_clover.txt),
# so it never collides with run_p.ps1's shared clover_p.img.
param(
  [string]$Tag = "wl_clover",
  [string]$Lb = "lb_wl.bin",
  [string]$Efi = "Sse42HvDxe_wl.efi",
  [int]$Seconds = 260,
  [string]$Master = "clover_x_master.img",
  [string]$StopMarker = "Run /init"
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg = Join-Path $b "bc_wl_clover.txt"
$com1 = Join-Path $b "com1_wl_Clover.out"
$com2 = Join-Path $b "com2_wl_Clover.out"
$log = Join-Path $b "bochs_wl_Clover.log"
$img = Join-Path $b "clover_wl.img"
$out = Join-Path $b "run_wl_Clover_$Tag.out"
$meta = Join-Path $b "run_wl_Clover_$Tag.meta.txt"
$env:BX_LOADFILE = Join-Path $b $Lb
foreach ($f in @($com1, $com2, $log, $out, $meta)) { Remove-Item $f -ErrorAction SilentlyContinue }
Copy-Item (Join-Path $b $Master) $img -Force
Remove-Item "$img.lock" -ErrorAction SilentlyContinue
function Sz([string]$Path) { if (Test-Path $Path) { (Get-Item $Path).Length } else { 0 } }
$markers = @($StopMarker -split ',' | Where-Object { $_ -ne "" })
$startedAt = (Get-Date).ToString("s")
$sw = [Diagnostics.Stopwatch]::StartNew()
$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = $bochs
$psi.Arguments = "-q -unlock -f `"$cfg`""
$psi.UseShellExecute = $false
$psi.CreateNoWindow = $true
$p = [System.Diagnostics.Process]::Start($psi)
$hit = ""
$timedOut = $false
while ($true) {
  $el = $sw.Elapsed.TotalSeconds
  if ($p.HasExited) { break }
  if ($el -ge $Seconds) { $timedOut = $true; break }
  Start-Sleep -Milliseconds 500
  if (Test-Path $com1) {
    $t = Get-Content $com1 -Raw -ErrorAction SilentlyContinue
    if ($t) {
      foreach ($m in $markers) { if ($t.Contains($m)) { $hit = $m; break } }
      if ($hit -ne "") { break }
    }
  }
}
$wall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
if (-not $p.HasExited) { try { $p.Kill() } catch {}; Start-Sleep -Milliseconds 800 }
$p.WaitForExit(5000) | Out-Null
$ec = if ($p.HasExited) { "exit " + $p.ExitCode } else { "killed-after-run" }
$state = if ($timedOut) { "EXHAUSTED-TIMEOUT" } elseif ($hit -ne "") { "marker-stop-within-budget" } else { "process-exited-early" }
$line = "=== Clover {0}: {1:N1}s wall (budget {2}s, {3}, {4}), hit='{5}', com1={6}B com2={7}B" -f `
  $Tag, $wall, $Seconds, $state, $ec, $hit, (Sz $com1), (Sz $com2)
$line | Set-Content $out
@(
  "mode=Clover", "tag=$Tag", "startedAt=$startedAt", "wall_s=$wall", "exit=$ec",
  "budget_s=$Seconds", "budgetState=$state", "hit=$hit", "loadfile=$Lb", "imageMaster=$Master",
  "lb_sha256=$((Get-FileHash (Join-Path $b $Lb) -Algorithm SHA256).Hash)",
  "efi=$Efi", "efi_sha256=$((Get-FileHash (Join-Path $b $Efi) -Algorithm SHA256).Hash)"
) | Set-Content $meta
$line
function Cnt([string]$Path, [string]$Pattern) {
  if (-not (Test-Path $Path)) { return 0 }
  return @(Select-String -Path $Path -Pattern $Pattern -SimpleMatch -ErrorAction SilentlyContinue).Count
}
$rows = [ordered]@{
  "com1 Run /init"      = @($com1, "Run /init")
  "com1 panic"          = @($com1, "Kernel panic")
  "com1 Brought up"     = @($com1, "smp: Brought up")
  "com1 Total CPUs"     = @($com1, "smpboot: Total of 2 processors activated")
  "com2 KAT PASS"       = @($com2, "KAT] PASS")
  "com2 KAT FAIL"       = @($com2, "KAT] FAIL")
  "com2 x2APIC OK"      = @($com2, "x2APIC self-test OK")
  "com2 S3 ARMED"       = @($com2, "[Sse42Hv] S3 ARMED")
  "com2 MADT 2 type9"   = @($com2, "MADT built: 2 type-9")
  "com2 VM-entry fail"  = @($com2, "VM-entry failure:")
  "com2 triple fault"   = @($com2, "GUEST TRIPLE FAULT")
  "log resetting"       = @($log, "resetting")
  "log check_CR0"       = @($log, "check_CR0")
}
foreach ($k in $rows.Keys) { "{0,-24} {1}" -f $k, (Cnt $rows[$k][0] $rows[$k][1]) }
if (Test-Path $com1) { "[com1 tail] " + ((Get-Content $com1 | Select-Object -Last 1) -replace "`r", "") }
if (Test-Path $com2) { "[com2 tail] " + ((Get-Content $com2 | Select-Object -Last 1) -replace "`r", "") }
exit 0
