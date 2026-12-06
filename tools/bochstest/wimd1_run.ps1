# Round 8 / 0xD1: KD-ON media + host ACK client + private VGA capture.
#
# Combines the two private tools:
#   * tools\kd_ack.py        -- ACKs/continues the kernel on the COM1 KD pipe
#   * bochstest\vga_cap_run.ps1 -- settled-frame BX_VGA_RGB capture (needs -Geom)
#
# The client writes into <art>\kdclient\ (a SUBDIRECTORY, because vga_cap_run
# clears top-level files in <art> at start; deleting an open redirect target
# would abort the run).  Frames/raw go to <art>\ and <art>\raw\.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\wimd1_run.ps1 -Tag wimd1 -Seconds 1200
param(
  [string]$Tag = "wimd1",
  [int]$Seconds = 1200,
  [string]$Container = "lb_wimd1.bin",
  [string]$Img = "winpe_usb4.img",
  [string]$ImgSrc = "tmp\kd\winpe_usb4.img",
  [string]$Geom = "1280x800x32,0xC0000000",
  [string]$ImgShaExpected = "EAC8B87D2C6E3F5F594CE53DB650E89BDFC95DFDE68727DEB27D3F382D15E282",
  [string]$FwShaExpected  = "231C9D414682EA34CE8C04C4FD39215702E965F97B11715CDC53EC59FE058F82"
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b = Join-Path $root "bochstest"
$art = Join-Path $root "symbols\kd\$Tag"
$kdout = Join-Path $art "kdclient"
$py = "C:\Python312\python.exe"

$busy = @(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'")
if ($busy.Count -gt 0) {
  $busy | ForEach-Object { Write-Host ("BUSY bochs pid={0} cmd={1}" -f $_.ProcessId, $_.CommandLine) }
  throw "refusing to start: a rig is already running"
}

$lbPath = Join-Path $b $Container
$cfg = Join-Path $b "bc_w_kdpipe.txt"
$fw = Join-Path $b "OVMFW.fd"
$src = Join-Path $root $ImgSrc
$imgDst = Join-Path $b $Img
foreach ($p in @($lbPath, $cfg, $fw, $src)) { if (-not (Test-Path $p)) { throw "missing $p" } }

# --- pre-run identity checks (must match the facts in the task) ---------------
$srcSha = (Get-FileHash $src -Algorithm SHA256).Hash
if ($srcSha -ne $ImgShaExpected) { throw "KD-ON image hash mismatch: $srcSha" }
$fwSha = (Get-FileHash $fw -Algorithm SHA256).Hash
if ($fwSha -ne $FwShaExpected) { throw "firmware hash mismatch: $fwSha" }
$lbSha = (Get-FileHash $lbPath -Algorithm SHA256).Hash

if ((Test-Path $imgDst) -and ((Get-FileHash $imgDst -Algorithm SHA256).Hash -eq $srcSha)) {
  Write-Host "media already staged: $imgDst"
} else {
  Copy-Item $src $imgDst -Force
}
if ((Get-FileHash $imgDst -Algorithm SHA256).Hash -ne $ImgShaExpected) { throw "staged image copy is corrupt" }

New-Item -ItemType Directory -Force -Path $kdout | Out-Null
Get-ChildItem $kdout -File -ErrorAction SilentlyContinue | Remove-Item -Force

$t0 = Get-Date
@(
  "tag         = $Tag",
  "startedAt   = $($t0.ToString('o'))",
  "seconds     = $Seconds",
  "image_src   = $ImgSrc  sha256=$srcSha",
  "image_stage = $imgDst  sha256=$((Get-FileHash $imgDst -Algorithm SHA256).Hash)",
  "container   = $Container  sha256=$lbSha",
  "firmware    = OVMFW.fd  sha256=$fwSha",
  "config      = bc_w_kdpipe.txt (com1 pipe-server \\.\pipe\kdcom1, com2 file)",
  "geom        = $Geom"
) | Set-Content (Join-Path $art "PRE_RUN.txt")

$clog = Join-Path $kdout "client.stdout.txt"
$cerr = Join-Path $kdout "client.stderr.txt"
$cp = Start-Process -FilePath $py -ArgumentList @(
        (Join-Path $root "tools\kd_ack.py"), "--pipe", '\\.\pipe\kdcom1',
        "--out", $kdout, "--seconds", ($Seconds + 120)) `
      -PassThru -WindowStyle Hidden -RedirectStandardOutput $clog -RedirectStandardError $cerr
Start-Sleep -Milliseconds 800
Write-Host "kd_ack client pid=$($cp.Id) out=$kdout"

& powershell -ExecutionPolicy Bypass -File (Join-Path $b "vga_cap_run.ps1") `
    -Tag $Tag -Seconds $Seconds -Config "bc_w_kdpipe.txt" `
    -Img $Img -LoadFile $Container -Geom $Geom -OutRoot "symbols\kd"
$rc = $LASTEXITCODE
$t1 = Get-Date
Write-Host ("=== vga_cap_run returned {0}; wall {1:N1}s ===" -f $rc, ($t1 - $t0).TotalSeconds)

try { if (-not $cp.HasExited) { $cp.Kill() } } catch {}
Start-Sleep -Milliseconds 500
try { $cp.WaitForExit(5000) | Out-Null } catch {}

# --- preserve the extra evidence vga_cap_run does not copy -------------------
$bochsLog = Join-Path $b "bochs_w_$Tag.log"
if (Test-Path $bochsLog) {
  $lsha = (Get-FileHash $bochsLog -Algorithm SHA256).Hash
  Copy-Item $bochsLog (Join-Path $art "bochs_w_$Tag.log") -Force
  $hits = Select-String -Path $bochsLog -Pattern 'resett|triple fault|PANIC|VMENTER|VMEXIT.*fail' -ErrorAction SilentlyContinue
  @("bochs log sha256=$lsha", "interesting lines: $(@($hits).Count)") + @($hits | ForEach-Object { $_.Line }) |
    Set-Content (Join-Path $art "bochs_scan.txt")
}
$serial = Join-Path $kdout "serial.log"
$serBytes = if (Test-Path $serial) { (Get-Item $serial).Length } else { 0 }
$kdEv = Join-Path $kdout "kd_events.txt"
$fatalN = 0
if (Test-Path $serial) {
  $txt = [Text.Encoding]::GetEncoding(28591).GetString([IO.File]::ReadAllBytes($serial))
  $fatalN = [regex]::Matches($txt, 'Fatal System Error').Count
}
@(
  "endedAt     = $($t1.ToString('o'))",
  "wall_s      = $([Math]::Round(($t1-$t0).TotalSeconds,1))",
  "vga_cap_rc  = $rc",
  "serial_bytes= $serBytes",
  "client_exit = $(if ($cp.HasExited) { $cp.ExitCode } else { 'killed' })",
  "fatal_hits  = $fatalN"
) | Set-Content (Join-Path $art "RUN.txt")

Write-Host "=== captures preserved in $art ==="
Get-ChildItem $art | Select-Object Length, Name | Format-Table -AutoSize
if (Test-Path $serial) {
  Write-Host "=== kd_events tail ==="
  if (Test-Path $kdEv) { Get-Content $kdEv -Tail 15 }
}
