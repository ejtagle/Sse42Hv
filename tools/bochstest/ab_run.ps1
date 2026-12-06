# A/B campaign runner: KD-ON WinPE media + host KD client + settled-frame VGA.
#
# Same rig as bochstest\d1_run.ps1, with a per-run records block that carries
# everything the A/B needs: wall time, bochs exit code, KD attach time, exit
# count, stop code + parameters, and whether the flight self-trigger fired.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\ab_run.ps1 -Tag ab_a1 -Seconds 900 -Container lb_repro_diag_prod.bin
param(
  [Parameter(Mandatory = $true)][string]$Tag,
  [int]$Seconds = 900,
  [string]$Container = "lb_repro_diag_prod.bin",
  [string]$Img = "winpe_usb4.img",
  [string]$ImgSrc = "tmp\kd\winpe_usb4.img",
  [string]$Geom = "1280x800x32,0xC0000000",
  [string]$Pipe = "\\.\pipe\kdcom1",
  [string]$Config = "bc_w_kdpipe.txt",
  [string]$ImgShaExpected = "EAC8B87D2C6E3F5F594CE53DB650E89BDFC95DFDE68727DEB27D3F382D15E282",
  [string]$FwShaExpected  = "231C9D414682EA34CE8C04C4FD39215702E965F97B11715CDC53EC59FE058F82",
  [switch]$AllowConcurrent
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b = Join-Path $root "bochstest"
$art = Join-Path $root "symbols\kd\$Tag"
$kdout = Join-Path $art "kdclient"
$py = "C:\Python312\python.exe"

if (-not $AllowConcurrent) {
  $busy = @(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'")
  if ($busy.Count -gt 0) {
    $busy | ForEach-Object { Write-Host ("BUSY bochs pid={0}" -f $_.ProcessId) }
    throw "refusing to start: a rig is already running"
  }
}

$lbPath = Join-Path $b $Container
$cfg = Join-Path $b $Config
$fw = Join-Path $b "OVMFW.fd"
$src = Join-Path $root $ImgSrc
$imgDst = Join-Path $b $Img
foreach ($p in @($lbPath, $cfg, $fw, $src)) { if (-not (Test-Path $p)) { throw "missing $p" } }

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
$clog = Join-Path $kdout "client.stdout.txt"
$cerr = Join-Path $kdout "client.stderr.txt"
$clientSeconds = $Seconds + 600
$cp = Start-Process -FilePath $py -ArgumentList @(
        (Join-Path $root "tools\kd_ack.py"), "--pipe", $Pipe,
        "--out", $kdout, "--seconds", $clientSeconds) `
      -PassThru -WindowStyle Hidden -RedirectStandardOutput $clog -RedirectStandardError $cerr
Start-Sleep -Milliseconds 800
Write-Host "kd_ack client pid=$($cp.Id) out=$kdout seconds=$clientSeconds"

#
# Run the VGA capture loop in a child process so this script can watch the KD
# client and stop Bochs within a couple of seconds of a captured bugcheck.
# Without that, a bugcheck at 460 s would still burn the full 900 s budget.
#
$vgaOut = Join-Path $kdout "vga_runner.stdout.txt"
$vgaErr = Join-Path $kdout "vga_runner.stderr.txt"
$vgaArgs = @(
  "-ExecutionPolicy", "Bypass",
  "-File", (Join-Path $b "vga_cap_run.ps1"),
  "-Tag", $Tag, "-Seconds", "$Seconds", "-Config", $Config,
  "-Img", $Img, "-LoadFile", $Container, "-Geom", $Geom,
  "-OutRoot", "symbols\kd"
)
$vp = Start-Process -FilePath "powershell" -ArgumentList $vgaArgs -PassThru `
        -WindowStyle Hidden -RedirectStandardOutput $vgaOut -RedirectStandardError $vgaErr
$stoppedAt = ""
while (-not $vp.HasExited) {
  Start-Sleep -Milliseconds 1000
  $stPath = Join-Path $kdout "status.txt"
  if (Test-Path $stPath) {
    $st = Get-Content $stPath -Raw -ErrorAction SilentlyContinue
    if ($st -and $st -match '^bugcheck') {
      # give the settled-frame writer time to accept the bugcheck screen
      Start-Sleep -Seconds 3
      $stoppedAt = "bugcheck"
      break
    }
  }
}
if ($stoppedAt -eq "bugcheck") {
  $needle = "bc_w_run_$Tag.txt"
  Get-CimInstance Win32_Process -Filter "Name='bochs.exe'" -ErrorAction SilentlyContinue |
    Where-Object { $_.CommandLine -and $_.CommandLine.Contains($needle) } |
    ForEach-Object { Write-Host ("stopping bochs pid={0} after bugcheck" -f $_.ProcessId); Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
  $vp.WaitForExit(20000) | Out-Null
}
$rc = $vp.ExitCode
if ($null -eq $rc) {
  $vp.WaitForExit()
  $rc = $vp.ExitCode
}
$t1 = Get-Date
Write-Host ("=== ab_run returned {0}; wall {1:N1}s (stop={2}) ===" -f $rc, ($t1 - $t0).TotalSeconds, $stoppedAt)

try { if (-not $cp.HasExited) { $cp.Kill() } } catch {}
Start-Sleep -Milliseconds 500
try { $cp.WaitForExit(5000) | Out-Null } catch {}

$bochsLog = Join-Path $b "bochs_w_$Tag.log"
if (Test-Path $bochsLog) {
  $lsha = (Get-FileHash $bochsLog -Algorithm SHA256).Hash
  Copy-Item $bochsLog (Join-Path $art "bochs_w_$Tag.log") -Force
}

$vgaMeta = Join-Path $art "vgacap_$Tag.meta.txt"
$vgaExit = ""
$vgaStop = ""
$vgaFrames = ""
if (Test-Path $vgaMeta) {
  foreach ($l in Get-Content $vgaMeta) {
    if ($l -match '^exit\s+=\s+(.*)$') { $vgaExit = $Matches[1] }
    if ($l -match '^stopReason\s+=\s+(.*)$') { $vgaStop = $Matches[1] }
    if ($l -match '^frames\s+=\s+(.*)$') { $vgaFrames = $Matches[1] }
  }
}
if ($stoppedAt -ne "") { $vgaStop = "$vgaStop/ab_stop=$stoppedAt" }

$serial = Join-Path $kdout "serial.log"
$serBytes = if (Test-Path $serial) { (Get-Item $serial).Length } else { 0 }
$kdEv = Join-Path $kdout "kd_events.txt"
$ev = if (Test-Path $kdEv) { Get-Content $kdEv } else { @() }
$fatalN = 0
if (Test-Path $serial) {
  $txt = [Text.Encoding]::GetEncoding(28591).GetString([IO.File]::ReadAllBytes($serial))
  $fatalN = [regex]::Matches($txt, 'Fatal System Error').Count
}
$verdict = Join-Path $kdout "VERDICT.txt"
$probeOk = @($ev | Select-String -Pattern 'MZ header OK|probe GetContext: status=0x0|probe KSPECIAL: Cr0=0x' -ErrorAction SilentlyContinue).Count

# KD attach = first packet that names the kernel base (the load-symbols report).
$attach = ""
foreach ($line in $ev) {
  if ($attach -eq "" -and $line -match '^\[\s*([0-9.]+)\]\s+kernel base = ') { $attach = [double]$Matches[1] }
}
$kdPkts = @($ev | Where-Object { $_ -match '^\[\s*[0-9.]+\]\s+<- ' }).Count
$kdCont = @($ev | Where-Object { $_ -match 'CONTINUE id=' -and $_ -match '^\[\s*[0-9.]+\]\s+-> ' }).Count
$kdFileIo = @($ev | Where-Object { $_ -match 'FILE_IO reply' }).Count
$bugLine = $ev | Where-Object { $_ -match '!!! KiBugCheckData: code=' } | Select-Object -Last 1
$bcCode = ""; $bcP1 = ""; $bcP2 = ""; $bcP3 = ""; $bcP4 = ""
if ($bugLine -and $bugLine -match 'code=0x([0-9A-Fa-f]+) p1=0x([0-9A-Fa-f]+) p2=0x([0-9A-Fa-f]+) p3=0x([0-9A-Fa-f]+) p4=0x([0-9A-Fa-f]+)') {
  $bcCode = $Matches[1]; $bcP1 = $Matches[2]; $bcP2 = $Matches[3]; $bcP3 = $Matches[4]; $bcP4 = $Matches[5]
}

# Hypervisor-side evidence from the COM2 copy inside the artefact directory.
$com2 = Join-Path $art "com2_w_$Tag.out"
$exits = ""
$katPass = ""; $katFail = ""
$trig = 0; $trigSup = 0; $slotMis = 0; $v30f = 0
if (Test-Path $com2) {
  $c2 = Get-Content $com2
  $ex = $c2 | Select-String -Pattern 'exits=(\d+)' -AllMatches
  if ($ex) {
    $nums = @()
    foreach ($m in $ex.Matches) { $nums += [int]$m.Groups[1].Value }
    if ($nums.Count -gt 0) { $exits = ($nums | Measure-Object -Maximum).Maximum }
  }
  $k = $c2 | Select-String -Pattern 'KAT\] === Summary: (\d+) passed, (\d+) failed' | Select-Object -Last 1
  if ($k -and $k.Line -match 'Summary: (\d+) passed, (\d+) failed') { $katPass = $Matches[1]; $katFail = $Matches[2] }
  $trig = @($c2 | Select-String -Pattern 'FLIGHT SELF-TRIGGER' -CaseSensitive).Count
  $trigSup = @($c2 | Select-String -Pattern 'FLIGHT self-trigger suppressed' -CaseSensitive).Count
  $slotMis = @($c2 | Select-String -Pattern 'GPR SLOT MISMATCH' -SimpleMatch).Count
  $v30f = @($c2 | Select-String -Pattern 'V30-F:' -SimpleMatch).Count
}
# The force test itself always runs one KAT and one self-test dump.
$selfTest = 0
if (Test-Path $com2) { $selfTest = @(Get-Content $com2 | Select-String -Pattern 'FLIGHT dump cpu0 why=self-test' -SimpleMatch).Count }

$rows = @(
  "tag          = $Tag",
  "startedAt    = $($t0.ToString('o'))",
  "endedAt      = $($t1.ToString('o'))",
  "wall_s       = $([Math]::Round(($t1-$t0).TotalSeconds,1))",
  "budget_s     = $Seconds",
  "vga_cap_rc   = $rc",
  "bochs_stop   = $vgaStop",
  "stop_trigger = $stoppedAt",
  "bochs_exit   = $vgaExit",
  "frames       = $vgaFrames",
  "image_src    = $ImgSrc  sha256=$srcSha",
  "image_stage  = $imgDst  sha256=$((Get-FileHash $imgDst -Algorithm SHA256).Hash)",
  "container    = $Container  sha256=$lbSha",
  "firmware     = OVMFW.fd  sha256=$fwSha",
  "config       = $Config  pipe=$Pipe",
  "geom         = $Geom",
  "kd_attach_s  = $attach",
  "kd_packets   = $kdPkts",
  "kd_continues = $kdCont",
  "kd_file_io   = $kdFileIo",
  "probe_lines  = $probeOk",
  "serial_bytes = $serBytes",
  "fatal_hits   = $fatalN",
  "exit_count   = $exits",
  "kat          = $katPass/$katFail",
  "selftest_dump= $selfTest",
  "self_trigger = $trig",
  "trigger_suppressed = $trigSup",
  "slot_mismatch= $slotMis",
  "v30f_lines   = $v30f",
  "bugcheck_code= $bcCode",
  "bc_p1        = $bcP1",
  "bc_p2        = $bcP2",
  "bc_p3        = $bcP3",
  "bc_p4        = $bcP4",
  "verdict      = $(if (Test-Path $verdict) { (Get-Content $verdict -TotalCount 1) } else { 'none' })"
)
$rows | Set-Content (Join-Path $art "RUN.txt")
Write-Host "=== $Tag record ==="
$rows | ForEach-Object { Write-Host $_ }

# Reclaim the 538 MB per-tag media copy; the source image and the hashes above
# are the evidence, not the copy.
Remove-Item (Join-Path $b "winpe_$Tag.img") -Force -ErrorAction SilentlyContinue
