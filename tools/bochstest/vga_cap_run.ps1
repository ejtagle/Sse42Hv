# PRIVATE VGA capture runner (BX_VGA_RGB) for the WinPE rig.
#
# Why this exists instead of wpe_run.ps1 -Frames:
#   * wpe_run.ps1 copies the raw dump as soon as its hash changes, which can
#     catch a *partial* write (4 MB written by fwrite in one shot);
#   * it only sets BX_VGA_RGB when -Geom is passed, and the instrumented Bochs
#     writes NOTHING unless BX_VGA_GEOM parses as "<w>x<h>x<bpp>,0x<lfb>"
#     (4 sscanf fields) -- that is the "no file at all" failure mode;
#   * it cannot report the write cadence (needed to know how stale a frame is).
#
# Here every frame is accepted only when the file is exactly the expected size
# AND its mtime is unchanged across two polls, then copied immediately to
# symbols\kd\vga\<Tag>\ (not the volatile shared bochstest dir) and converted
# with tools\raw2png.py.  Every completed write is logged to know the cadence.
#
#   -Tag <name> -Seconds <budget> [-Config bc_....txt] [-Img master.img]
#   [-LoadFile lb_....bin] [-Geom "1280x800x32,0xC0000000"]
#   [-Pipe "\\.\pipe\kdcom1_<tag>"] [-DiskMode volatile]
#
# Parallel use (two or more instances at once): the KD pipe and the disk mode
# are the two things this script used to inherit from the shared base config.
# Pass -Pipe to rewrite com1 to this instance's own pipe name, and -DiskMode
# volatile to boot the master image through a per-instance redolog instead of
# copying it and writing it flat.  Both default to "" = the previous behaviour,
# so existing callers (ab_run.ps1 et al.) are unchanged.
param(
  [string]$Tag = "vgacap1",
  [int]$Seconds = 120,
  [string]$Config = "bc_vgacap_static.txt",
  [string]$Img = "",
  [string]$LoadFile = "",
  [string]$Geom = "1280x800x32,0xC0000000",
  [string]$OutRoot = "symbols\kd\vga",
  [string]$Pipe = "",
  [string]$DiskMode = ""
)

$ErrorActionPreference = "Stop"
$root  = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b     = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$py    = "C:\Users\ejtagle\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe"
$cfg   = Join-Path $b $Config

if ($Geom -notmatch '^(\d+)x(\d+)x(\d+),(0x[0-9A-Fa-f]+)$') {
  throw "Geom must be <w>x<h>x<bpp>,0x<lfb> -- got '$Geom'"
}
$ImgW = [int]$Matches[1]; $ImgH = [int]$Matches[2]; $ImgBpp = [int]$Matches[3]
$EXPECTED = $ImgW * $ImgH * ($ImgBpp / 8)

$out    = Join-Path $root (Join-Path $OutRoot $Tag)
$rawDir = Join-Path $out "raw"
New-Item -ItemType Directory -Force -Path $rawDir | Out-Null
Get-ChildItem $out -File -ErrorAction SilentlyContinue | Remove-Item -Force
Get-ChildItem $rawDir -File -ErrorAction SilentlyContinue | Remove-Item -Force

$com1 = Join-Path $b "com1_w_$Tag.out"
$com2 = Join-Path $b "com2_w_$Tag.out"
$log  = Join-Path $b "bochs_w_$Tag.log"
$vgaTxt = Join-Path $b "vga_w_$Tag.txt"
$key  = Join-Path $b "key_w_$Tag.txt"
$rgb  = Join-Path $b "vga_rgb_$Tag.bin"
$meta = Join-Path $b "vgacap_$Tag.meta.txt"
$runCfg = Join-Path $b "bc_w_run_$Tag.txt"
foreach ($f in @($com1,$com2,$log,$meta,$key,$vgaTxt,$rgb,$runCfg)) {
  Remove-Item $f -ErrorAction SilentlyContinue
}
New-Item -ItemType File -Path $key -Force | Out-Null

# private firmware / flash copies
Copy-Item (Join-Path $b "OVMFW.fd") (Join-Path $b "OVMF_$Tag.fd") -Force
Copy-Item (Join-Path $b "flash_z_master.fd") (Join-Path $b "flash_$Tag.fd") -Force

$cfgText = Get-Content $cfg -Raw
$cfgText = $cfgText -replace 'OVMF_[A-Za-z0-9_]+\.fd', "OVMF_$Tag.fd"
$cfgText = $cfgText -replace 'flash_[A-Za-z0-9_]+\.fd', "flash_$Tag.fd"
$cfgText = $cfgText -replace 'com1_w_[A-Za-z0-9_]+\.out', "com1_w_$Tag.out"
$cfgText = $cfgText -replace 'com2_w_[A-Za-z0-9_]+\.out', "com2_w_$Tag.out"
$cfgText = $cfgText -replace 'bochs_w_[A-Za-z0-9_]+\.log', "bochs_w_$Tag.log"
$imgMasterPath = ""
if ($Img -ne "") {
  $imgMasterPath = Join-Path $b $Img
  if (-not (Test-Path $imgMasterPath)) { throw "image not found: $imgMasterPath" }
  if ($DiskMode -eq "volatile") {
    # read-only master + a per-instance redolog: no 500 MB copy, no shared writer.
    # Every substitution is anchored to the ata0-master line so com1/com2 modes
    # (pipe-server / file) are never touched.
    $jrn = Join-Path $b "par\vol_$Tag"
    $cfgText = $cfgText -replace '(?m)^(ata0-master:[^\r\n]*?)path="[^"]*"', ('${1}path="' + $imgMasterPath + '"')
    $cfgText = $cfgText -replace '(?m)^(ata0-master:[^\r\n]*?)mode=[A-Za-z-]+', '${1}mode=volatile'
    if ($cfgText -match '(?m)^ata0-master:.*journal=') {
      $cfgText = $cfgText -replace '(?m)^(ata0-master:.*?)journal="[^"]*"', ('${1}journal="' + $jrn + '"')
    } else {
      $cfgText = $cfgText -replace '(?m)^(ata0-master:[^\r\n]*)$', ('${1}, journal="' + $jrn + '"')
    }
  } else {
    Copy-Item $imgMasterPath (Join-Path $b "winpe_$Tag.img") -Force
    $cfgText = $cfgText -replace 'winpe_usb[0-9]*\.img', "winpe_$Tag.img"
    $cfgText = $cfgText -replace 'winpe_[A-Za-z0-9_]+\.img', "winpe_$Tag.img"
  }
}
if ($Pipe -ne "") {
  $cfgText = $cfgText -replace '(?m)^com1:\s*.*$', ('com1: enabled=1, mode=pipe-server, dev="' + $Pipe + '"')
}
Set-Content -Path $runCfg -Value $cfgText -NoNewline

$env:BX_VGA_DUMP = $vgaTxt
$env:BX_KEYINJECT = $key
$env:BX_VGA_RGB = $rgb
$env:BX_VGA_GEOM = $Geom
if ($LoadFile -ne "") { $env:BX_LOADFILE = (Join-Path $b $LoadFile) }
else { Remove-Item Env:BX_LOADFILE -ErrorAction SilentlyContinue }
Remove-Item Env:BX_TRACE -ErrorAction SilentlyContinue
Remove-Item Env:BX_MEMDUMP -ErrorAction SilentlyContinue

# pre-run hashes (recorded in the meta; the image must never change under us)
$fwSha  = (Get-FileHash (Join-Path $b "OVMF_$Tag.fd") -Algorithm SHA256).Hash
$imgSha = if ($imgMasterPath -ne "") { (Get-FileHash $imgMasterPath -Algorithm SHA256).Hash } else { "" }
$lbSha  = if ($LoadFile -ne "") { (Get-FileHash (Join-Path $b $LoadFile) -Algorithm SHA256).Hash } else { "" }

$writes = New-Object System.Collections.Generic.List[string]
$frames = New-Object System.Collections.Generic.List[string]
$writes.Add("write_idx,wall_s,utc,raw_sha256")
$frames.Add("frame,wall_s,utc,raw_sha256,png_sha256,writes_seen,raw_file,png_file")

$startedAt = (Get-Date).ToString("o")
$sw = [Diagnostics.Stopwatch]::StartNew()
$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = $bochs
$psi.Arguments = "-q -unlock -f `"$runCfg`""
$psi.UseShellExecute = $false
$psi.CreateNoWindow = $true
$psi.RedirectStandardError = $true
$psi.RedirectStandardOutput = $true
$p = [System.Diagnostics.Process]::Start($psi)

$nWrites = 0
$nFrames = 0
$lastMtime = 0
$lastHash = ""
$reason = ""
$lastHeartbeat = 0.0

try {
  while ($true) {
    if ($p.HasExited) { $reason = "process-exited"; break }
    $el = $sw.Elapsed.TotalSeconds
    if ($el -ge $Seconds) { $reason = "budget"; break }
    Start-Sleep -Milliseconds 150

    # bounded liveness line to stdout every 15 s (background job visibility)
    if (($el - $lastHeartbeat) -ge 15.0) {
      $lastHeartbeat = $el
      $sz = if (Test-Path $rgb) { (Get-Item $rgb).Length } else { -1 }
      $c1 = if (Test-Path $com1) { (Get-Item $com1).Length } else { 0 }
      $c2 = if (Test-Path $com2) { (Get-Item $com2).Length } else { 0 }
      "heartbeat t={0:N0}s frames={1} writes={2} rgbsize={3} com1={4} com2={5}" -f @($el, $nFrames, $nWrites, $sz, $c1, $c2)
    }

    if (-not (Test-Path $rgb)) { continue }
    $fi = Get-Item $rgb -ErrorAction SilentlyContinue
    if ($null -eq $fi) { continue }
    if ($fi.Length -ne $EXPECTED) { continue }          # write still in flight
    $mt = $fi.LastWriteTimeUtc.Ticks
    if ($mt -eq $lastMtime) { continue }                # already handled

    # accept only a write that has settled: same size AND same mtime twice
    Start-Sleep -Milliseconds 120
    $fi2 = Get-Item $rgb -ErrorAction SilentlyContinue
    if ($null -eq $fi2) { continue }
    if ($fi2.Length -ne $EXPECTED -or $fi2.LastWriteTimeUtc.Ticks -ne $mt) { continue }

    $lastMtime = $mt
    $nWrites++
    $rawHash = (Get-FileHash $rgb -Algorithm SHA256).Hash
    $wallNow = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
    $writes.Add(("{0},{1},{2},{3}" -f $nWrites, $wallNow, (Get-Date).ToString("o"), $rawHash))

    if ($rawHash -ne $lastHash) {
      $lastHash = $rawHash
      $nFrames++
      $stamp = [int][Math]::Round($wallNow)
      $base = "frame_{0:D2}_{1}s" -f $nFrames, $stamp
      $rawCopy = Join-Path $rawDir "$base.bin"
      Copy-Item $rgb $rawCopy -Force
      if ((Get-Item $rawCopy).Length -eq $EXPECTED) {
        $png = Join-Path $out "$base.png"
        & $py (Join-Path $root "tools\raw2png.py") $rawCopy $png $ImgW $ImgH $ImgBpp | Out-Null
        $rsha = (Get-FileHash $rawCopy -Algorithm SHA256).Hash
        $psha = (Get-FileHash $png -Algorithm SHA256).Hash
        $farr = @($nFrames, $wallNow, (Get-Date).ToString("o"), $rsha, $psha, $nWrites, ($base + ".bin"), ($base + ".png"))
        $frames.Add(("{0},{1},{2},{3},{4},{5},{6},{7}" -f $farr))
      }
    }
  }
}
finally {
  $wall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
  $endedAt = (Get-Date).ToString("o")
  if (-not $p.HasExited) {
    try { $p.Kill() } catch {}
    Start-Sleep -Milliseconds 500
  }
  $p.WaitForExit(5000) | Out-Null
  $ec = if ($p.HasExited) { $p.ExitCode } else { "unknown" }
  $stderrTxt = ""; $outTxt = ""
  try { $stderrTxt = $p.StandardError.ReadToEnd() } catch {}
  try { $outTxt = $p.StandardOutput.ReadToEnd() } catch {}
  if ($stderrTxt -ne "") { Set-Content -Path (Join-Path $out "bochs_stderr_$Tag.txt") -Value $stderrTxt }
  if ($outTxt -ne "") { Set-Content -Path (Join-Path $out "bochs_stdout_$Tag.txt") -Value $outTxt }

  # evidence copies (small logs) + capture tables
  foreach ($src in @($com1, $com2)) {
    if (Test-Path $src) { Copy-Item $src (Join-Path $out (Split-Path $src -Leaf)) -Force }
  }
  $writes | Set-Content (Join-Path $out "writes_$Tag.csv")
  $frames | Set-Content (Join-Path $out "frames_$Tag.csv")

  $lastWriteAt = $null
  if ($nWrites -gt 0) { $lastWriteAt = ($writes[$nWrites] -split ',')[1] }
  @(
    "tag            = $Tag",
    "startedAt      = $startedAt",
    "endedAt        = $endedAt",
    "wall_s         = $wall",
    "exit           = $ec",
    "stopReason     = $reason",
    "budget_s       = $Seconds",
    "geom           = $Geom",
    "expected_bytes = $EXPECTED",
    "frames         = $nFrames",
    "writes         = $nWrites",
    "lastWriteAt_s  = $lastWriteAt",
    "lastWriteAge_s= $(if ($null -ne $lastWriteAt) { [Math]::Round($wall - [double]$lastWriteAt,1) } else { '' })",
    "config         = $Config",
    "pipe           = $(if ($Pipe -ne '') { $Pipe } else { '(from base config)' })",
    "disk_mode      = $(if ($DiskMode -ne '') { $DiskMode } else { 'flat copy' })",
    "image          = $Img",
    "image_sha256   = $imgSha",
    "loadfile       = $LoadFile",
    "loadfile_sha256= $lbSha",
    "firmware_sha256= $fwSha",
    "com1_bytes     = $(if (Test-Path $com1) { (Get-Item $com1).Length } else { 0 })",
    "com2_bytes     = $(if (Test-Path $com2) { (Get-Item $com2).Length } else { 0 })",
    "log_bytes      = $(if (Test-Path $log) { (Get-Item $log).Length } else { 0 })",
    "outdir         = $out"
  ) | Set-Content $meta
  Copy-Item $meta (Join-Path $out (Split-Path $meta -Leaf)) -Force

  #
  # Crash scoring (content-aware).  The old campaign automation treated "frame
  # hash changed" as the crash signal, so a real bugcheck whose stop code
  # differed from the reference hash was scored CLEAN (a 0xA at 839 s was only
  # found by eyeballing the last frame).  tools\crash_detect.py inspects the
  # frame: known BSOD hashes, a dominant blue field, light text, and "changed
  # and then stopped changing".  It also always saves <out>\last_frame.bin/.png.
  # Never let a detector failure fail the run.
  #
  try {
    $scoreLine = (& $py (Join-Path $root "tools\crash_detect.py") --run $out --line 2>&1) -join " "
    Add-Content -Path $meta -Value ("crash_score     = " + $scoreLine)
    $crashVerdict = if ($scoreLine -match '^(CRASH|CLEAN|UNKNOWN)') { $Matches[1] } else { "UNKNOWN" }
    Add-Content -Path $meta -Value ("crash_verdict   = " + $crashVerdict)
    Copy-Item $meta (Join-Path $out (Split-Path $meta -Leaf)) -Force
  } catch {
    Add-Content -Path $meta -Value ("crash_score     = detector-error: " + $_.Exception.Message)
  }

  $fin = @($Tag, $wall, $reason, $ec, $nFrames, $nWrites, $EXPECTED, $out)
  "=== vgacap {0}: {1:N1}s wall, stop={2}, exit={3}, frames={4}, writes={5}, geomexpected={6}B, out={7}" -f $fin
}
