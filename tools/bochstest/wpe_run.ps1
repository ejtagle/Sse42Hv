# PRIVATE WinPE rig runner (Windows 11 25H2 under Bochs/OVMF).
#
#   -Tag <name> -Seconds <budget> [-Firmware <fd>] [-Flash <fd>] [-Config <txt>]
#
# Every file it touches is private:
#   OVMF_w.fd / flash_w.fd   copies of the master firmware images (read only)
#   com1_w_<Tag>.out         OVMF debug (COM1, 115200) -- firmware side
#   com2_w_<Tag>.out         hypervisor debug (COM2)   -- our driver
#   bochs_w_<Tag>.log        Bochs device log
#   vga_w_<Tag>.txt          live 80x25 text screen (BX_VGA_DUMP, on change)
#   key_w_<Tag>.txt          key-injection file (BX_KEYINJECT)
#   wpe_<Tag>.meta.txt       wall time, exit code, budget state, sizes
#
# The ISO is attached by bc_w_ovmf.txt as ata0-slave (cdrom).
param(
  [string]$Tag = "base1",
  [int]$Seconds = 180,
  [string]$Firmware = "OVMF_w.fd",
  [string]$Flash = "flash_w.fd",
  [string]$FwMaster = "OVMFW.fd",
  [string]$Config = "bc_w_ovmf.txt",
  [string]$StopMarker = "",
  [int]$StallSeconds = 0,
  [switch]$NoFresh,
  [string]$LoadFile = "",
  [string]$Geom = "",
  [int]$Frames = 0,
  [string]$KickMarker = "",
  [int]$KickCount = 0,
  [string]$KickKey = " ",
  [string]$Img = "",
  [switch]$Trace,
  [string]$MemDump = ""
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg = Join-Path $b $Config
$iso = "C:\WinPE_amd64\WinPE_25H2.iso"

$com1 = Join-Path $b "com1_w_$Tag.out"
$com2 = Join-Path $b "com2_w_$Tag.out"
$log = Join-Path $b "bochs_w_$Tag.log"
$vga = Join-Path $b "vga_w_$Tag.txt"
$key = Join-Path $b "key_w_$Tag.txt"
$meta = Join-Path $b "wpe_$Tag.meta.txt"

foreach ($f in @($com1, $com2, $log, $meta, $key)) { Remove-Item $f -ErrorAction SilentlyContinue }
# keep any previous vga_dump: it is only rewritten on change, an empty screen
# would otherwise leave a stale file looking like a live screen.
Remove-Item $vga -ErrorAction SilentlyContinue
New-Item -ItemType File -Path $key -Force | Out-Null

if (-not $NoFresh) {
  Copy-Item (Join-Path $b $FwMaster) (Join-Path $b $Firmware) -Force
  Copy-Item (Join-Path $b "flash_z_master.fd") (Join-Path $b $Flash) -Force
}

# Bochs writes the firmware paths from the config; rewrite them for private copies.
$cfgText = Get-Content $cfg -Raw
$cfgText = $cfgText -replace 'OVMF_[A-Za-z0-9]+\.fd', $Firmware
$cfgText = $cfgText -replace 'flash_[A-Za-z0-9_]+\.fd', $Flash
$cfgText = $cfgText -replace 'com1_w_[A-Za-z0-9_]+\.out', "com1_w_$Tag.out"
$cfgText = $cfgText -replace 'com2_w_[A-Za-z0-9_]+\.out', "com2_w_$Tag.out"
$cfgText = $cfgText -replace 'bochs_w_[A-Za-z0-9_]+\.log', "bochs_w_$Tag.log"
# private disk image: OVMF writes its NvVars file into the first FAT partition,
# so the master image must never be used directly.
if ($Img -ne "") {
  $imgMaster = Join-Path $b $Img
  $imgPriv = Join-Path $b "winpe_$Tag.img"
  Copy-Item $imgMaster $imgPriv -Force
  $cfgText = $cfgText -replace 'winpe_usb[0-9]*\.img', "winpe_$Tag.img"
  $cfgText = $cfgText -replace 'winpe_[A-Za-z0-9_]+\.img', "winpe_$Tag.img"
}
$runCfg = Join-Path $b "bc_w_run_$Tag.txt"
Set-Content -Path $runCfg -Value $cfgText -NoNewline

$env:BX_VGA_DUMP = $vga
$env:BX_KEYINJECT = $key
if ($LoadFile -ne "") { $env:BX_LOADFILE = Join-Path $b $LoadFile } else { Remove-Item Env:BX_LOADFILE -ErrorAction SilentlyContinue }
$rgb = Join-Path $b "vga_rgb_$Tag.bin"
Remove-Item $rgb -ErrorAction SilentlyContinue
if ($Geom -ne "") {
  $env:BX_VGA_RGB = $rgb
  $env:BX_VGA_GEOM = $Geom
} else {
  Remove-Item Env:BX_VGA_RGB -ErrorAction SilentlyContinue
  Remove-Item Env:BX_VGA_GEOM -ErrorAction SilentlyContinue
}
$frameDir = Join-Path $b "frames_$Tag"
if ($Frames -gt 0) { New-Item -ItemType Directory -Force -Path $frameDir | Out-Null }
$tracePath = Join-Path $b "trace_$Tag.txt"
Remove-Item $tracePath -ErrorAction SilentlyContinue
if ($Trace) { $env:BX_TRACE = $tracePath } else { Remove-Item Env:BX_TRACE -ErrorAction SilentlyContinue }
# -MemDump "<hexaddr>,<len>,<seconds>"  -> one physical-memory dump after N seconds
$dumpPath = ""
if ($MemDump -ne "") {
  $parts = $MemDump -split ','
  $dumpAddr = $parts[0]
  # Bochs parses the length with %lu: it must be DECIMAL (0x2000 would parse as 0)
  $dumpLen = [int]$parts[1]
  $dumpAfter = [int]$parts[2]
  $dumpPath = Join-Path $b ("memdump_$Tag" + "_" + ($dumpAddr -replace '^0x','') + ".bin")
  Remove-Item $dumpPath -ErrorAction SilentlyContinue
  $env:BX_MEMDUMP = "$dumpAddr,$dumpLen,$dumpPath,$($dumpAfter * 50)"
} else {
  Remove-Item Env:BX_MEMDUMP -ErrorAction SilentlyContinue
}

function Sz([string]$Path) { if (Test-Path $Path) { (Get-Item $Path).Length } else { 0 } }

$markers = @($StopMarker -split ',' | Where-Object { $_ -ne "" })
$startedAt = (Get-Date).ToString("s")
$sw = [Diagnostics.Stopwatch]::StartNew()
$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = $bochs
$psi.Arguments = "-q -unlock -f `"$runCfg`""
$psi.UseShellExecute = $false
$psi.CreateNoWindow = $true
$psi.RedirectStandardError = $true
$psi.RedirectStandardOutput = $true
$p = [System.Diagnostics.Process]::Start($psi)
$pidB = $p.Id
$hit = ""
$lastSize = -1
$lastGrowth = 0.0
$timedOut = $false
$stalled = $false
$frameN = 0
$frameLastHash = ""
$lastFrameAt = 0.0
$kickN = 0
$lastKickAt = -100.0
while ($true) {
  $el = $sw.Elapsed.TotalSeconds
  if ($p.HasExited) { break }
  if ($el -ge $Seconds) { $timedOut = $true; break }
  Start-Sleep -Milliseconds 500
  $s = (Sz $com1) + (Sz $com2)
  if ($s -ne $lastSize) { $lastSize = $s; $lastGrowth = $el }
  if ($StallSeconds -gt 0 -and $el -gt 30 -and ($el - $lastGrowth) -ge $StallSeconds) { $stalled = $true; break }
  if (Test-Path $com1) {
    $t = Get-Content $com1 -Raw -ErrorAction SilentlyContinue
    if ($t) {
      foreach ($m in $markers) { if ($t.Contains($m)) { $hit = $m; break } }
      if ($hit -ne "") { break }
    }
  }
  if (Test-Path $com2) {
    $t2 = Get-Content $com2 -Raw -ErrorAction SilentlyContinue
    if ($t2) {
      foreach ($m in $markers) { if ($t2.Contains($m)) { $hit = "com2:" + $m; break } }
      if ($hit -ne "") { break }
      if ($KickMarker -ne "" -and $kickN -lt $KickCount -and ($el - $lastKickAt) -ge 2.0 -and
          $t2.Contains($KickMarker)) {
        Add-Content -Path $key -Value $KickKey -NoNewline
        $kickN++
        $lastKickAt = $el
      }
    }
  }
  if ($Frames -gt 0 -and (Test-Path $rgb) -and ($el - $lastFrameAt) -ge 2.0) {
    $lastFrameAt = $el
    try {
      $h = (Get-FileHash $rgb -Algorithm SHA256).Hash
      if ($h -ne $frameLastHash -and (Get-Item $rgb).Length -gt 1000000) {
        $frameLastHash = $h
        $frameN++
        Copy-Item $rgb (Join-Path $frameDir ("frame_{0:D3}_{1:N0}s.bin" -f $frameN, $el)) -Force
      }
    } catch {}
  }
}
$wall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
$endedAt = (Get-Date).ToString("s")
if (-not $p.HasExited) {
  try { $p.Kill() } catch {}
  Start-Sleep -Milliseconds 800
}
$p.WaitForExit(5000) | Out-Null
$ec = if ($p.HasExited) { "exit " + $p.ExitCode } else { "killed-after-run" }
$stderrTxt = ""
try { $stderrTxt = $p.StandardError.ReadToEnd() } catch {}
$outTxt = ""
try { $outTxt = $p.StandardOutput.ReadToEnd() } catch {}
if ($stderrTxt -ne "") { Set-Content -Path (Join-Path $b "wpe_$Tag.stderr.txt") -Value $stderrTxt }
if ($outTxt -ne "") { Set-Content -Path (Join-Path $b "wpe_$Tag.stdout.txt") -Value $outTxt }

$budgetState = if ($timedOut) { "EXHAUSTED-TIMEOUT" } elseif ($stalled) { "STALLED-NO-OUTPUT" } elseif ($hit -ne "") { "marker-stop-within-budget" } else { "process-exited-early" }

$isoSha = (Get-FileHash $iso -Algorithm SHA256).Hash
$fwSha = (Get-FileHash (Join-Path $b $Firmware) -Algorithm SHA256).Hash

@(
  "tag         = $Tag",
  "startedAt   = $startedAt",
  "endedAt     = $endedAt",
  "wall_s      = $wall",
  "exit        = $ec",
  "budget_s    = $Seconds",
  "budgetState = $budgetState",
  "hit         = $hit",
  "bochs_pid   = $pidB",
  "config      = $Config",
  "firmware    = $Firmware",
  "firmware_sha256 = $fwSha",
  "iso         = $iso",
  "iso_sha256  = $isoSha",
  "com1_bytes  = $(Sz $com1)",
  "com2_bytes  = $(Sz $com2)",
  "log_bytes   = $(Sz $log)",
  "vga_bytes   = $(Sz $vga)"
) | Set-Content $meta

$line = "=== WinPE {0}: {1:N1}s wall (budget {2}s, {3}, {4}), hit='{5}', com1={6}B com2={7}B log={8}B" -f `
  $Tag, $wall, $Seconds, $budgetState, $ec, $hit, (Sz $com1), (Sz $com2), (Sz $log)
if (Test-Path $rgb) { Copy-Item $rgb (Join-Path $b "vga_final_$Tag.bin") -Force }
$line
exit 0
