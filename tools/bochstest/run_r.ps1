# PRIVATE verification rig for the regress-f investigation (batch F Clover stall).
#   -Clover : private clover_r.img (freshly copied from a private master before
#             every run), private com1/com2/log, private lb_r*.bin container.
#   -Ovmf   : private OVMF_r.fd/flash_r.fd copies, private com1/com2/log.
# Nothing shared (clover_bios.img, OVMF_st.fd, flash_st.fd, bc_*.txt) is written.
param(
  [Parameter(Mandatory = $true)][ValidateSet("Ovmf", "Clover")][string]$Mode,
  [string]$Tag = "t1",
  [int]$Seconds = 0,
  [string]$Lb = "lb_r.bin",
  [switch]$KeepImage
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
if ($Mode -eq "Ovmf") {
  $cfg  = Join-Path $b "bc_r_ovmf.txt"
  $com1 = Join-Path $b "com1_r_st.out"
  $com2 = Join-Path $b "com2_r_st.out"
  $log  = Join-Path $b "bochs_r_st.log"
} else {
  $cfg  = Join-Path $b "bc_r_clover.txt"
  $com1 = Join-Path $b "com1_r_clover.out"
  $com2 = Join-Path $b "com2_r_clover.out"
  $log  = Join-Path $b "bochs_r_clover.log"
}
$out  = Join-Path $b "run_r_$($Mode)_$Tag.out"
$err  = Join-Path $b "run_r_$($Mode)_$Tag.err"
$env:BX_LOADFILE = Join-Path $b $Lb

if ($Seconds -le 0) { $Seconds = if ($Mode -eq "Ovmf") { 420 } else { 130 } }
Remove-Item $com1, $com2, $log, $out, $err -ErrorAction SilentlyContinue

if ($Mode -eq "Clover") {
  if (-not $KeepImage) {
    Copy-Item (Join-Path $b "clover_r_master.img") (Join-Path $b "clover_r.img") -Force
  }
  Remove-Item (Join-Path $b "clover_r.img.lock") -ErrorAction SilentlyContinue
} else {
  Copy-Item (Join-Path $b "flash_r_master.fd") (Join-Path $b "flash_r.fd") -Force
}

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
function Sz([string]$Path) { if (Test-Path $Path) { (Get-Item $Path).Length } else { 0 } }

# archive this run's artifacts under the tag
foreach ($pair in @(@($com1, "com1_r_$($Mode)_$Tag.out"), @($com2, "com2_r_$($Mode)_$Tag.out"),
                    @($log, "bochs_r_$($Mode)_$Tag.log"))) {
  if (Test-Path $pair[0]) { Copy-Item $pair[0] (Join-Path $b $pair[1]) -Force }
}

"=== {0} {1}: {2:N1}s wall, hit='{3}', com1={4}B com2={5}B log={6}B" -f `
  $Mode, $Tag, $sw.Elapsed.TotalSeconds, $hit, (Sz $com1), (Sz $com2), (Sz $log)
$rows = if ($Mode -eq "Ovmf") {
  [ordered]@{
    "com1 SELFTEST entry"   = @($com1, "[SELFTEST] entry")
    "com1 timer fired"      = @($com1, "[SELFTEST] timer fired - booting kernel")
    "com1 Decompressing"    = @($com1, "Decompressing Linux")
    "com1 Run /init"        = @($com1, "Run /init")
    "com1 panic"            = @($com1, "Kernel panic")
    "com1 Linux version"    = @($com1, "Linux version")
    "com2 KAT PASS"         = @($com2, "KAT] PASS")
    "com2 KAT FAIL"         = @($com2, "KAT] FAIL")
    "com2 x2APIC OK"        = @($com2, "x2APIC self-test OK")
    "com2 S3 ARMED"         = @($com2, "[Sse42Hv] S3 ARMED")
    "com2 VM-entry fail"    = @($com2, "VM-entry failure:")
    "com2 hv CPUID leaf OK" = @($com2, "guest CPUID hypervisor leaf OK")
    "com2 hv CPUID leaf FAIL"=@($com2, "guest CPUID hypervisor leaf FAIL")
  }
} else {
  [ordered]@{
    "com1 SELFTEST entry"   = @($com1, "[SELFTEST] entry")
    "com1 timer fired"      = @($com1, "[SELFTEST] timer fired - booting kernel")
    "com1 Decompressing"    = @($com1, "Decompressing Linux")
    "com1 Run /init"        = @($com1, "Run /init")
    "com1 panic"            = @($com1, "Kernel panic")
    "com1 Linux version"    = @($com1, "Linux version")
    "log resetting"         = @($log, "resetting")
    "log 3rd (13) exception"= @($log, "3rd (13) exception")
    "log check_CR0"         = @($log, "check_CR0")
    "log gate flood"        = @($log, "gate descriptor is not valid")
    "com2 KAT PASS"         = @($com2, "KAT] PASS")
    "com2 VM-entry fail"    = @($com2, "VM-entry failure:")
    "com2 root NMI"         = @($com2, "root NMI:")
  }
}
foreach ($k in $rows.Keys) { "{0,-26} {1}" -f $k, (Cnt $rows[$k][0] $rows[$k][1]) }
if (Test-Path $com1) {
  "[com1 tail] " + ((Get-Content $com1 | Select-Object -Last 1) -replace "`r", "")
}
