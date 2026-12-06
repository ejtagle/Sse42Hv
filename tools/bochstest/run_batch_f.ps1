# Private Sse42Hv verification rigs for batch F.
#   -Ovmf  : private OVMF_f.fd + flash_f.fd + lb_f.bin, wait for "Run /init"
#   -Clover: private clover_f.img, fixed wall time
# Every file it touches is a private "*_f_*" copy; the shared clover_bios.img,
# flash_st.fd, OVMF_st.fd and bc_*.txt are never opened for write.
param(
  [Parameter(Mandatory = $true)][ValidateSet("Ovmf", "Clover")][string]$Mode,
  [string]$Tag = "f1",
  [int]$Seconds = 0
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg = if ($Mode -eq "Ovmf") { Join-Path $root "bochstest\bc_f_ovmf.txt" } else { Join-Path $root "bochstest\bc_f_clover.txt" }
$com1 = if ($Mode -eq "Ovmf") { Join-Path $root "bochstest\com1_f_st.out" } else { Join-Path $root "bochstest\com1_f_clover.out" }
$com2 = if ($Mode -eq "Ovmf") { Join-Path $root "bochstest\com2_f_st.out" } else { Join-Path $root "bochstest\com2_f_clover.out" }
$log  = if ($Mode -eq "Ovmf") { Join-Path $root "bochstest\bochs_f_st.log" } else { Join-Path $root "bochstest\bochs_f_clover.log" }
$out  = Join-Path $root "bochstest\run_f_$($Mode)_$Tag.out"
$err  = Join-Path $root "bochstest\run_f_$($Mode)_$Tag.err"
$env:BX_LOADFILE = Join-Path $root "bochstest\lb_f.bin"

if ($Seconds -le 0) { $Seconds = if ($Mode -eq "Ovmf") { 400 } else { 150 } }
Remove-Item $com1, $com2, $log, $out, $err -ErrorAction SilentlyContinue
Remove-Item (Join-Path $root "bochstest\clover_f.img.lock") -ErrorAction SilentlyContinue

$sw = [Diagnostics.Stopwatch]::StartNew()
$p = Start-Process -FilePath $bochs -ArgumentList @("-q", "-unlock", "-f", $cfg) `
  -PassThru -NoNewWindow -RedirectStandardOutput $out -RedirectStandardError $err
$hit = ""
while ($sw.Elapsed.TotalSeconds -lt $Seconds -and -not $p.HasExited) {
  Start-Sleep -Milliseconds 1000
  if (Test-Path $com1) {
    $t = Get-Content $com1 -Raw -ErrorAction SilentlyContinue
    if ($t) {
      if ($t.Contains("Run /init")) { $hit = "Run /init"; break }
      if ($t.Contains("Kernel panic")) { $hit = "panic"; break }
    }
  }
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
$common = [ordered]@{
  "com2 KAT PASS"          = @($com2, "KAT] PASS")
  "com2 KAT FAIL"          = @($com2, "KAT] FAIL")
  "com2 VM-entry fail"     = @($com2, "VM-entry failure:")
  "com2 root NMI"          = @($com2, "root NMI:")
  "com2 hv CPUID leaf OK"  = @($com2, "guest CPUID hypervisor leaf OK")
  "com2 hv CPUID leaf FAIL"= @($com2, "guest CPUID hypervisor leaf FAIL")
  "com1 Decompressing"     = @($com1, "Decompressing Linux")
  "com1 Run /init"         = @($com1, "Run /init")
  "com1 panic"             = @($com1, "Kernel panic")
}
$ovmf = [ordered]@{
  "com2 x2APIC OK"         = @($com2, "x2APIC self-test OK")
  "com2 S3 ARMED"          = @($com2, "[Sse42Hv] S3 ARMED")
  "com2 MADT 2 type9"      = @($com2, "MADT built: 2 type-9")
}
$clover = [ordered]@{
  "log invalid gate"       = @($log, "gate descriptor is not valid")
  "log check_CR0"          = @($log, "check_CR0")
  "log resetting"          = @($log, "resetting")
  "com1 SELFTEST entry"    = @($com1, "[SELFTEST] entry")
  "com1 low page fail"     = @($com1, "low page allocation failed")
}
$rows = if ($Mode -eq "Ovmf") { [ordered]@{} + $common + $ovmf } else { [ordered]@{} + $common + $clover }
foreach ($k in $rows.Keys) { "{0,-24} {1}" -f $k, (Cnt $rows[$k][0] $rows[$k][1]) }
if (Test-Path $com2) {
  Select-String -Path $com2 -Pattern 'exception bitmap readback|pin-ctrls=|detected [0-9]+ logical' |
    Select-Object -Last 3 | ForEach-Object { "  >" + $_.Line.Trim() }
}
if (Test-Path $com1) {
  Select-String -Path $com1 -Pattern 'smp: Brought up|Run /init' |
    Select-Object -Last 2 | ForEach-Object { "  |" + $_.Line.Trim() }
}
