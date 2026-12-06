# PRIVATE Clover S3 verification rig (run_y.ps1).
#
#   boots bochstest/clover_s3b.img (new boot7 with S3SaveStateDxe in
#   DUETEFIMAINFVX64 + released CLOVERX64.efi tree + SelfTest.efi harness) on
#   the SeaBIOS/Bochs rig, waits for the S3 policy line and for the guest to
#   reach "Run /init", then stops the emulator.
#
# Every file it touches is private ("*_y_*"); the shared rig files
# (clover_bios.img, bc_*.txt, com*_*.out of other tags) are never written.
# Only the bochs process it started itself is killed, and only after checking
# that its command line points at bochstest\bc_y_s3b.txt.
param(
  [string]$Tag = "s3b",
  [int]$Seconds = 240,
  [string]$Cfg = "bc_y_s3b.txt",
  [string]$Com = "y_s3b",
  [string]$Image = "clover_s3b.img",
  [switch]$KeepRunning
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg  = Join-Path $b $Cfg
$com1 = Join-Path $b "com1_$Com.out"
$com2 = Join-Path $b "com2_$Com.out"
$log  = Join-Path $b "bochs_$Com.log"
$img  = Join-Path $b $Image
$out  = Join-Path $b "run_y_$Tag.out"
$err  = Join-Path $b "run_y_$Tag.err"
$meta = Join-Path $b "run_y_$Tag.meta.txt"
$env:BX_LOADFILE = Join-Path $b "lb_y_s3.bin"

foreach ($f in @($com1, $com2, $log, $out, $err, $meta)) { Remove-Item $f -ErrorAction SilentlyContinue }
Remove-Item (Join-Path $b "clover_s3b.img.lock") -ErrorAction SilentlyContinue
if (-not (Test-Path $img)) { throw "missing $img (run _y/make_clover_s3b.py first)" }

function Get-Text([string]$Path) {
  if (-not (Test-Path $Path)) { return "" }
  try { return [System.IO.File]::ReadAllText($Path) } catch { return "" }
}

$sw = [Diagnostics.Stopwatch]::StartNew()
$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = $bochs
$psi.Arguments = "-q -unlock -f `"$cfg`""
$psi.UseShellExecute = $false
$psi.CreateNoWindow = $true
$p = [System.Diagnostics.Process]::Start($psi)

$s3Policy = ""
$armed    = ""
$notFound = ""
$reachedInit = $false
$state = "timeout"
while ($true) {
  $el = $sw.Elapsed.TotalSeconds
  if ($p.HasExited) { $state = "exited"; break }
  if ($el -ge $Seconds) { $state = "timeout"; break }
  Start-Sleep -Milliseconds 1000
  $c2 = Get-Text $com2
  if ($c2 -match 'ACPI S3 policy:\s*([A-Z]+)') { $s3Policy = $Matches[1] }
  if ($c2 -match 'S3 ARMED: dispatch hook registered') { $armed = "yes" }
  if ($c2 -match 'no EFI_S3_SAVE_STATE_PROTOCOL') { $notFound = "yes" }
  if ($c2 -match 'Run /init|Freeing unused kernel|init\b.*reached|=== Summary') { $reachedInit = $true }
  # Stop as soon as the picture is complete: S3 verdict + guest past init.
  if (($s3Policy -ne "" -or $notFound -eq "yes") -and $reachedInit) { $state = "complete"; break }
}

# Kill only our own bochs, and only if its command line is the private config.
$killed = $false
if (-not $p.HasExited -and -not $KeepRunning) {
  $cl = (Get-CimInstance Win32_Process -Filter "ProcessId=$($p.Id)" -ErrorAction SilentlyContinue).CommandLine
  if ($cl -and $cl -like "*$Cfg*") {
    $p.Kill(); $killed = $true
    Start-Sleep -Milliseconds 500
  }
}
$wall = [int]$sw.Elapsed.TotalSeconds
$exit = if ($p.HasExited) { $p.ExitCode } else { "killed" }

$c2 = Get-Text $com2
$c1 = Get-Text $com1
$res = [ordered]@{
  tag = $Tag; state = $state; wall_seconds = $wall; bochs_exit = $exit; killed = $killed
  s3_policy = $s3Policy; s3_armed = $armed; s3_not_found = $notFound
  reached_init = $reachedInit
  com2_bytes = $c2.Length; com1_bytes = $c1.Length
  pcd_line = ([regex]::Match($c2, 'S3ResumeInit: PcdSse42HvS3Enable runtime value = \d+')).Value
  kat_summary = ([regex]::Match($c2, '=== Summary: [^=]*===')).Value
  check_cr0 = ([regex]::Match($c2, 'check_CR0[^\r\n]*')).Value
  resets = ([regex]::Match($c2, 'resets[^\r\n]{0,40}')).Value
}
($res.GetEnumerator() | ForEach-Object { "{0}={1}" -f $_.Key, $_.Value }) -join "`n" | Set-Content $out -Encoding ASCII
($res.GetEnumerator() | ForEach-Object { "{0}={1}" -f $_.Key, $_.Value }) -join "`n" | Set-Content $meta -Encoding ASCII
$res.GetEnumerator() | ForEach-Object { "{0}={1}" -f $_.Key, $_.Value }

