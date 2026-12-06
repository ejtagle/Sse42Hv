# Private Sse42Hv verification rigs for batch C.
#   -Ovmf  : OVMF_st.fd firmware, wait for Linux "Run /init"
#   -Clover: Clover/SeaBIOS chain, fixed wall time
# Every file it touches is a private "*_c_*" copy; the shared clover_bios.img,
# flash_st.fd and bc_*.txt are never opened for write.
param(
  [Parameter(Mandatory = $true)][ValidateSet("Ovmf", "Clover")][string]$Mode,
  [string]$Tag = "c1",
  [int]$Seconds = 0
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg = if ($Mode -eq "Ovmf") { Join-Path $root "bochstest\bc_c_ovmf.txt" } else { Join-Path $root "bochstest\bc_c_clover.txt" }
$com1 = if ($Mode -eq "Ovmf") { Join-Path $root "bochstest\com1_c_st.out" } else { Join-Path $root "bochstest\com1_c_clover.out" }
$com2 = if ($Mode -eq "Ovmf") { Join-Path $root "bochstest\com2_c_st.out" } else { Join-Path $root "bochstest\com2_c_clover.out" }
$log  = if ($Mode -eq "Ovmf") { Join-Path $root "bochstest\bochs_c_st.log" } else { Join-Path $root "bochstest\bochs_c_clover.log" }
$out  = Join-Path $root "bochstest\run_c_$($Mode)_$Tag.out"
$err  = Join-Path $root "bochstest\run_c_$($Mode)_$Tag.err"
$env:BX_LOADFILE = Join-Path $root "bochstest\lb_c.bin"

if ($Seconds -le 0) { $Seconds = if ($Mode -eq "Ovmf") { 420 } else { 150 } }
Remove-Item $com1, $com2, $log, $out, $err -ErrorAction SilentlyContinue
Remove-Item (Join-Path $root "bochstest\clover_c.img.lock") -ErrorAction SilentlyContinue

$sw = [Diagnostics.Stopwatch]::StartNew()
$p = Start-Process -FilePath $bochs -ArgumentList @("-q", "-unlock", "-f", $cfg) `
  -PassThru -NoNewWindow -RedirectStandardOutput $out -RedirectStandardError $err
$hit = ""
while ($sw.Elapsed.TotalSeconds -lt $Seconds -and -not $p.HasExited) {
  Start-Sleep -Milliseconds 1000
  if (Test-Path $com1) {
    $t = Get-Content $com1 -Raw -ErrorAction SilentlyContinue
    if ($t) {
      if ($Mode -eq "Ovmf" -and $t.Contains("Run /init")) { $hit = "Run /init"; break }
      if ($Mode -eq "Clover" -and $t.Contains("driver LoadImage")) { $hit = "driver LoadImage" }
      if ($t.Contains("Kernel panic")) { $hit = "panic"; break }
    }
  }
  if ($Mode -eq "Clover" -and $hit -ne "" -and $Seconds -le 90 -and $sw.Elapsed.TotalSeconds -ge 75) { break }
}
if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force; Start-Sleep -Milliseconds 800 }

function Cnt([string]$Path, [string]$Pattern) {
  if (-not (Test-Path $Path)) { return 0 }
  return @(Select-String -Path $Path -Pattern $Pattern -SimpleMatch -ErrorAction SilentlyContinue).Count
}

Write-Output ("=== {0} {1}: {2:N1}s wall, hit='{3}', com1={4}B com2={5}B log={6}B" -f `
  $Mode, $Tag, $sw.Elapsed.TotalSeconds, $hit,
  (Get-Item $com1 -ErrorAction SilentlyContinue).Length,
  (Get-Item $com2 -ErrorAction SilentlyContinue).Length,
  (Get-Item $log -ErrorAction SilentlyContinue).Length)
$rows = [ordered]@{
  "com2 KAT PASS"        = @($com2, "KAT] PASS")
  "com2 KAT FAIL"        = @($com2, "KAT] FAIL")
  "com2 x2APIC OK"       = @($com2, "x2APIC self-test OK")
  "com2 S3 ARMED"        = @($com2, "[Sse42Hv] S3 ARMED")
  "com2 VM86 skip line"  = @($com2, "VM86: unhandled #GP #")
  "com2 VM86 skip summ"  = @($com2, "skip reports used")
  "com2 string io"       = @($com2, "VM86: string I/O")
  "com2 HLT parked"      = @($com2, "VM86: HLT ->")
  "com2 thunk entry"     = @($com2, "thunk: VM86 entry")
  "com2 VME lost"        = @($com2, "CR4.VME lost")
  "com2 VM-entry fail"   = @($com2, "VM-entry failure:")
  "com2 intr-drop"       = @($com2, "intr-drop=")
  "com2 vm86 deliver"    = @($com2, "VM86: delivering vector")
  "com1 Decompressing"   = @($com1, "Decompressing Linux")
  "com1 Run /init"       = @($com1, "Run /init")
  "com1 panic"           = @($com1, "Kernel panic")
  "com1 SELFTEST entry"  = @($com1, "[SELFTEST] entry")
  "com1 LoadImage"       = @($com1, "[SELFTEST] kernel LoadImage")
  "com1 StartImage"      = @($com1, "[SELFTEST] kernel StartImage")
  "com2 SELFTEST entry"  = @($com2, "[SELFTEST] entry")
  "log invalid gate"     = @($log, "gate descriptor is not valid")
  "log check_CR0"        = @($log, "check_CR0")
  "log resetting"        = @($log, "resetting")
  "log VMENTER FAIL"     = @($log, "VMENTER FAIL:")
}
foreach ($k in $rows.Keys) { "{0,-22} {1}" -f $k, (Cnt $rows[$k][0] $rows[$k][1]) }
if (Test-Path $com2) {
  Get-Content $com2 | Select-String -Pattern 'KAT\] (FAIL|=== Summary)' | Select-Object -Last 2 |
    ForEach-Object { "  |" + $_.Line.Trim() }
  # last skip total, if any
  $sk = Get-Content $com2 | Select-String -Pattern 'VM86: unhandled #GP #(\d+)' | Select-Object -Last 1
  if ($sk) { "  |last skip: " + $sk.Line.Trim() }
}
