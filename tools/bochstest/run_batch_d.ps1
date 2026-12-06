# Private Sse42Hv verification rigs for batch D.
#   -Ovmf  : private OVMF_d.fd + flash_d.fd, wait for Linux "Run /init"
#   -Clover: private clover_d.img (Clover/SeaBIOS chain), fixed wall time
# Every file it touches is a private "*_d_*" copy; the shared clover_bios.img,
# flash_st.fd, OVMF_st.fd and bc_*.txt are never opened for write.
param(
  [Parameter(Mandatory = $true)][ValidateSet("Ovmf", "Clover")][string]$Mode,
  [string]$Tag = "d1",
  [int]$Seconds = 0
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg = if ($Mode -eq "Ovmf") { Join-Path $root "bochstest\bc_d_ovmf.txt" } else { Join-Path $root "bochstest\bc_d_clover.txt" }
$com1 = if ($Mode -eq "Ovmf") { Join-Path $root "bochstest\com1_d_st.out" } else { Join-Path $root "bochstest\com1_d_clover.out" }
$com2 = if ($Mode -eq "Ovmf") { Join-Path $root "bochstest\com2_d_st.out" } else { Join-Path $root "bochstest\com2_d_clover.out" }
$log  = if ($Mode -eq "Ovmf") { Join-Path $root "bochstest\bochs_d_st.log" } else { Join-Path $root "bochstest\bochs_d_clover.log" }
$out  = Join-Path $root "bochstest\run_d_$($Mode)_$Tag.out"
$err  = Join-Path $root "bochstest\run_d_$($Mode)_$Tag.err"
$env:BX_LOADFILE = Join-Path $root "bochstest\lb_d.bin"

if ($Seconds -le 0) { $Seconds = if ($Mode -eq "Ovmf") { 420 } else { 115 } }
Remove-Item $com1, $com2, $log, $out, $err -ErrorAction SilentlyContinue
Remove-Item (Join-Path $root "bochstest\clover_d.img.lock") -ErrorAction SilentlyContinue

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
  if ($Mode -eq "Clover" -and $hit -ne "" -and $Seconds -le 130 -and $sw.Elapsed.TotalSeconds -ge 110) { break }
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
  "com2 KAT summary"     = @($com2, "KAT] === Summary")
  "com2 x2APIC OK"       = @($com2, "x2APIC self-test OK")
  "com2 S3 ARMED"        = @($com2, "[Sse42Hv] S3 ARMED")
  "com2 LMA derive OK"   = @($com2, "LMA derive self-test OK")
  "com2 detected 1 CPU"  = @($com2, "detected 1 logical CPU(s)")
  "com2 detected 2 CPU"  = @($com2, "detected 2 logical CPU(s)")
  "com2 MADT 1 advertised" = @($com2, "advertise local APIC id")
  "com2 VM86 skip line"  = @($com2, "VM86: unhandled #GP #")
  "com2 VM-entry fail"   = @($com2, "VM-entry failure:")
  "com2 VMENTER FAIL"    = @($log, "VMENTER FAIL:")
  "com2 IPI"             = @($com2, "IPI: ICR=")
  "com1 Decompressing"   = @($com1, "Decompressing Linux")
  "com1 Run /init"       = @($com1, "Run /init")
  "com1 panic"           = @($com1, "Kernel panic")
  "com1 SELFTEST entry"  = @($com1, "[SELFTEST] entry")
  "com1 low page fail"   = @($com1, "low page allocation failed")
  "com1 pref="           = @($com1, "bzImage: pref=")
  "com1 LoadImage"       = @($com1, "[SELFTEST] kernel LoadImage")
  "com1 StartImage"      = @($com1, "[SELFTEST] kernel StartImage")
  "com1 cmdline ->"      = @($com1, "[SELFTEST] cmdline ->")
  "log invalid gate"     = @($log, "gate descriptor is not valid")
  "log check_CR0"        = @($log, "check_CR0")
  "log resetting"        = @($log, "resetting")
  "log 3rd exception"    = @($log, "3rd (13) exception")
}
foreach ($k in $rows.Keys) { "{0,-24} {1}" -f $k, (Cnt $rows[$k][0] $rows[$k][1]) }
if (Test-Path $com2) {
  Get-Content $com2 | Select-String -Pattern 'KAT\] (FAIL|=== Summary)' | Select-Object -Last 2 |
    ForEach-Object { "  |" + $_.Line.Trim() }
}
