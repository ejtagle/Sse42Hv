# PRIVATE KD-off WinPE experiment (kernel-past-kd-break).
#
# Route 1: the test image's EFI BCD has debug=no / bootdebug=no, so the kernel
# should not take its initial DbgBreakPointWithStatus break and should just
# boot.  Run 1 CPU with bc_w_disk1.txt (the 2-CPU EBS AP-park defect needs the
# v25 fix; with it bc_w_disk.txt also reaches the kernel), driver/container =
# lb_v24diag.bin or lb_v25diag.bin (both have the bounded POSTEBS trace so the
# ExitBootServices moment is visible).
#
#   powershell -ExecutionPolicy Bypass -File bochstest\kd0_run.ps1 -Tag kd2 -Seconds 900 `
#       -Config bc_w_disk.txt -Container lb_v25diag.bin
param(
  [int]$Seconds = 1200,
  [string]$Tag = "kd0",
  [string]$Config = "bc_w_disk1.txt",
  [string]$Container = "lb_v24diag.bin"
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b = Join-Path $root "bochstest"
$art = Join-Path $root "symbols\kd\$Tag"

$busy = @(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'")
if ($busy.Count -gt 0) {
  $busy | ForEach-Object { Write-Host ("BUSY bochs pid={0} cmd={1}" -f $_.ProcessId, $_.CommandLine) }
  throw "refusing to start: a rig is already running"
}

$imgPath = Join-Path $b "winpe_usb5.img"
$lbPath  = Join-Path $b $Container
$fwPath  = Join-Path $b "OVMFW.fd"
$isoPath = "C:\WinPE_amd64\WinPE_25H2.iso"
foreach ($p in @($imgPath, $lbPath, $fwPath, $isoPath)) {
  if (-not (Test-Path $p)) { throw "missing $p" }
}
Write-Host "=== pre-run artifacts ==="
Write-Host ("config={0}  container={1}" -f $Config, $Container)
foreach ($p in @($imgPath, $lbPath, $fwPath, $isoPath)) {
  Write-Host ("{0}  {1:N0} B  sha256={2}" -f (Split-Path $p -Leaf), (Get-Item $p).Length,
              (Get-FileHash $p -Algorithm SHA256).Hash)
}

New-Item -ItemType Directory -Force -Path $art | Out-Null

$t0 = Get-Date
& powershell -ExecutionPolicy Bypass -File (Join-Path $b "wpe_run.ps1") `
    -Tag $Tag -Seconds $Seconds -Config $Config `
    -LoadFile $Container -Img "winpe_usb5.img" `
    -Geom "1280x800x32,0xC0000000" -Frames 400
$rc = $LASTEXITCODE
$t1 = Get-Date
Write-Host ("=== wpe_run returned {0}; wall {1:N1}s ===" -f $rc, ($t1 - $t0).TotalSeconds)

# ---- preserve every capture before another run can reuse the name ----
$names = @("com1_w_$Tag.out", "com2_w_$Tag.out", "bochs_w_$Tag.log", "vga_w_$Tag.txt",
           "wpe_$Tag.meta.txt", "vga_rgb_$Tag.bin", "vga_final_$Tag.bin")
foreach ($n in $names) {
  $src = Join-Path $b $n
  if (Test-Path $src) { Copy-Item $src (Join-Path $art $n) -Force }
}
$fd = Join-Path $b "frames_$Tag"
if (Test-Path $fd) {
  $dst = Join-Path $art "frames_$Tag"
  New-Item -ItemType Directory -Force -Path $dst | Out-Null
  Copy-Item (Join-Path $fd "*") $dst -Force
}
$runlog = Join-Path $root "symbols\kd\$Tag\RUN.txt"
@(
  "tag         = $Tag",
  "startedAt   = $($t0.ToString('s'))",
  "endedAt     = $($t1.ToString('s'))",
  "wall_s      = $([Math]::Round(($t1-$t0).TotalSeconds,1))",
  "wpe_run_rc  = $rc",
  "config      = $Config",
  "image       = winpe_usb5.img sha256=$((Get-FileHash $imgPath -Algorithm SHA256).Hash)",
  "container   = $Container sha256=$((Get-FileHash $lbPath -Algorithm SHA256).Hash)",
  "firmware    = OVMFW.fd sha256=$((Get-FileHash $fwPath -Algorithm SHA256).Hash)",
  "iso         = $isoPath sha256=$((Get-FileHash $isoPath -Algorithm SHA256).Hash)",
  "bcd         = tmp\BCD_nodbg.bcd sha256=$((Get-FileHash (Join-Path $root 'tmp\BCD_nodbg.bcd') -Algorithm SHA256).Hash) (debug=0 bootdebug=0)"
) | Set-Content $runlog
Write-Host "=== captures preserved in $art ==="
Get-ChildItem $art | Select-Object Length, Name | Format-Table -AutoSize
