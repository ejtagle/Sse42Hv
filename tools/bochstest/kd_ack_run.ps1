# Route 2: KD enabled (the KD BCD image) + a minimal host-side ACK/continue
# client on a Bochs serial *pipe-server* COM1.  (The socket backend cannot
# receive host->guest bytes in this build: BX_HAVE_SELECT=0.  The Windows
# named-pipe backend does, via PeekNamedPipe/ReadFile.)
#
#   powershell -ExecutionPolicy Bypass -File bochstest\kd_ack_run.ps1 -Tag kd5 -Seconds 1100
param(
  [int]$Seconds = 1100,
  [string]$Tag = "kdA",
  [string]$Container = "lb_v25diag.bin",
  [string]$Pipe = '\\.\pipe\kdcom1'
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b = Join-Path $root "bochstest"
$art = Join-Path $root "symbols\kd\$Tag"
$py = "C:\Python312\python.exe"

$busy = @(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'")
if ($busy.Count -gt 0) {
  $busy | ForEach-Object { Write-Host ("BUSY bochs pid={0} cmd={1}" -f $_.ProcessId, $_.CommandLine) }
  throw "refusing to start: a rig is already running"
}

$imgMaster = Join-Path $b "winpe_usb4.img"   # KD BCD: debug=yes (EAC8B87D...)
$lbPath = Join-Path $b $Container
$iso = "C:\WinPE_amd64\WinPE_25H2.iso"
foreach ($p in @($imgMaster, $lbPath, $iso)) { if (-not (Test-Path $p)) { throw "missing $p" } }

New-Item -ItemType Directory -Force -Path $art | Out-Null
Get-ChildItem $art -File -ErrorAction SilentlyContinue | Remove-Item -Force

Write-Host "=== pre-run artifacts ==="
foreach ($p in @($imgMaster, $lbPath, (Join-Path $b "OVMFW.fd"), $iso)) {
  Write-Host ("{0}  {1:N0} B  sha256={2}" -f (Split-Path $p -Leaf), (Get-Item $p).Length,
              (Get-FileHash $p -Algorithm SHA256).Hash)
}
Write-Host "COM1 pipe: $Pipe"

$clog = Join-Path $art "client.stdout.txt"
$cerr = Join-Path $art "client.stderr.txt"
$t0 = Get-Date
$cp = Start-Process -FilePath $py -ArgumentList @((Join-Path $root "tools\kd_ack.py"),
        "--pipe", $Pipe, "--out", $art, "--seconds", ($Seconds + 60)) -PassThru -WindowStyle Hidden `
        -RedirectStandardOutput $clog -RedirectStandardError $cerr
Start-Sleep -Milliseconds 800
Write-Host "client pid=$($cp.Id)"

& powershell -ExecutionPolicy Bypass -File (Join-Path $b "wpe_run.ps1") `
    -Tag $Tag -Seconds $Seconds -Config "bc_w_kdpipe.txt" `
    -LoadFile $Container -Img "winpe_usb4.img" `
    -Geom "1280x800x32,0xC0000000" -Frames 400
$rc = $LASTEXITCODE
$t1 = Get-Date
Write-Host ("=== wpe_run returned {0}; wall {1:N1}s ===" -f $rc, ($t1 - $t0).TotalSeconds)

try { if (-not $cp.HasExited) { $cp.Kill() } } catch {}
Start-Sleep -Milliseconds 500

$names = @("com2_w_$Tag.out", "bochs_w_$Tag.log", "vga_w_$Tag.txt", "wpe_$Tag.meta.txt",
           "vga_rgb_$Tag.bin", "vga_final_$Tag.bin")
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
$serial = Join-Path $art "serial.log"
if (Test-Path $serial) { Copy-Item $serial (Join-Path $art "com1_w_$Tag.out") -Force }
@(
  "tag         = $Tag  (route 2: KD ON + ACK/continue client)",
  "startedAt   = $($t0.ToString('s'))",
  "endedAt     = $($t1.ToString('s'))",
  "wall_s      = $([Math]::Round(($t1-$t0).TotalSeconds,1))",
  "wpe_run_rc  = $rc",
  "image       = winpe_usb4.img (KD BCD) sha256=$((Get-FileHash $imgMaster -Algorithm SHA256).Hash)",
  "container   = $Container sha256=$((Get-FileHash $lbPath -Algorithm SHA256).Hash)",
  "firmware    = OVMFW.fd sha256=$((Get-FileHash (Join-Path $b 'OVMFW.fd') -Algorithm SHA256).Hash)",
  "iso         = $iso sha256=$((Get-FileHash $iso -Algorithm SHA256).Hash)",
  "com1        = Bochs serial pipe-server $Pipe (KD debugport=1)"
) | Set-Content (Join-Path $art "RUN.txt")
Write-Host "=== captures preserved in $art ==="
Get-ChildItem $art | Select-Object Length, Name | Format-Table -AutoSize
