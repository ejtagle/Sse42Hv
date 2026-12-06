# run_par.ps1 -- ONE Bochs rig instance, fully derived from its tag.
#
# This is the parallel-aware evolution of bochstest\run_p.ps1 / run_master.ps1 /
# vga_cap_run.ps1.  Those scripts derive some paths from a tag but assume they
# own the machine (blocking "a rig is already running" check, a fixed KD pipe
# taken from the base config, flat writable disk copies, no claim protocol).
# Here every writable resource is a function of -Tag:
#
#   config        bochstest\par\bc_<tag>.txt
#   bochs log     bochstest\par\bochs_<tag>.log
#   COM1          bochstest\par\com1_<tag>.out      (or the KD pipe below)
#   COM2          bochstest\par\com2_<tag>.out
#   KD pipe       \\.\pipe\kdcom1_<tag>             (pipe-server, KD client told the name)
#   VGA frames    bochstest\par\vga_rgb_<tag>.bin   (BX_VGA_RGB + BX_VGA_GEOM)
#   VGA text      bochstest\par\vga_<tag>.txt
#   key injection bochstest\par\key_<tag>.txt
#   dbg log/rc    bochstest\par\dbg_<tag>.log / rc_<tag>.txt
#   firmware      bochstest\par\OVMF_<tag>.fd  +  flash_<tag>.fd
#   disk journal  bochstest\par\vol_<tag>.XXXXXX    (mode=volatile overlay)
#   evidence      symbols\kd\<tag>\                 (copied before the run files are removed)
#
# Disk images: the master is opened READ-ONLY by Bochs in volatile mode; every
# guest write lands in the per-instance redolog.  -DiskMode copy gives a private
# flat copy instead (used only when a base must be writable).
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File bochstest\par\run_par.ps1 `
#       -Mode Ovmf -Tag par_a1 -Seconds 300
#
param(
  [Parameter(Mandatory = $true)][ValidateSet("Ovmf", "Clover", "WinPE")][string]$Mode,
  [Parameter(Mandatory = $true)][string]$Tag,
  [int]$Seconds = 300,
  [string]$BaseConfig = "",
  [string]$Master = "",
  [string]$Lb = "",
  [string]$Efi = "",
  [string]$DiskMode = "auto",
  [string]$StopMarker = "",
  [int]$SuspendWindow = 0,
  [int]$StallSeconds = 120,
  [switch]$Kd,
  [switch]$NoKdClient,
  [switch]$Frames,
  [string]$Geom = "1280x800x32,0xC0000000",
  [int]$CpuCount = 0,
  [int]$MaxLogMB = 32,
  [int]$MaxComMB = 16,
  [int]$MaxFrames = 16,
  [int]$FrameEvery = 20,
  [int]$KdClientSeconds = 0,
  [int]$KdBreakAt = 0,
  [int]$KdLate = 0,
  [string]$PoolId = "",
  [int]$Slot = 0,
  [string]$Bochs = "",
  [string]$RingAddr = "",
  [int]$RingSize = 0x11000,
  [switch]$Ring,
  [switch]$BochsDebugger,
  [switch]$Force,
  [switch]$SkipBuildCheck,
  [switch]$AllowForeignBochs
)
$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "par_common.ps1")

$paths = Get-ParPaths $Tag
Initialize-ParDirs
$py = Get-ParPython

#
# Bochs binary.  The shared obj-release\bochs.exe is the production rig; a run
# that drains the guest's memory log ring must use the BX_LOG_RING build
# (tools\build_bochs_ring.ps1 -> obj-release\bochs-logring.exe) and name it
# here, so the RESULT records which binary produced the evidence.
#
$bochsExe = if ($Bochs -ne "") { $Bochs } else { $script:ParBochs }
if (-not (Test-Path $bochsExe)) { throw "bochs binary not found: $bochsExe" }
$bochsExe = (Resolve-Path $bochsExe).Path
$bochsSha = Get-ParSha256 $bochsExe

#
# Memory log ring capture.  The guest reserves the ring and announces its
# physical address on the Bochs announce ports, so -Ring alone selects it:
# BX_LOG_RING=<tag-derived file>.  -RingAddr is kept only as an optional fixed
# pre-announcement (legacy form 0x<base>,0x<size>,<file>).  The output path
# comes from the tag like every other writable resource, so two parallel ring
# instances write two different files.
#
$ringActive = $Ring -or ($RingAddr -ne "")
if ($RingAddr -ne "" -and ($RingAddr -notmatch '^0x[0-9A-Fa-f]+$')) {
  throw "RingAddr must be a hex physical address like 0x3FF00000 (got '$RingAddr')"
}
if ($ringActive -and $RingSize -lt 0x2000) { throw "RingSize must be >= 0x2000 (got $RingSize)" }
if ($ringActive -and -not (Test-Path $bochsExe)) { throw "ring transport needs a bochs binary with BX_LOG_RING: $bochsExe" }


# ---------------------------------------------------------------------------
# Mode presets.  Every value is only a default; -BaseConfig/-Master/-Lb/-Efi
# override it so one runner covers all rigs.
# ---------------------------------------------------------------------------
$preset = @{
  Ovmf = @{
    BaseConfig = "bc_master_ovmf.txt"; Lb = "par\lb_par_lin.bin"
    Efi = "Sse42HvDxe_masterlin.efi"; Master = ""; StopMarker = "Run /init"
    FirmwareMaster = "OVMF_z.fd"; DiskMode = "none"
  }
  Clover = @{
    BaseConfig = "bc_master_s3.txt"; Lb = "par\lb_par_s3.bin"
    Efi = "Sse42HvDxe_masterlin.efi"; Master = "clover_n_s3_master.img"
    StopMarker = "S3INIT: WAKE-OK"; FirmwareMaster = ""; DiskMode = "volatile"
  }
  WinPE = @{
    BaseConfig = "bc_w_kdpipe.txt"; Lb = "lb_repro_diag_prod.bin"
    Efi = "Sse42HvDxe_masterlin.efi"; Master = "winpe_usb4.img"
    StopMarker = ""; FirmwareMaster = "OVMFW.fd"; DiskMode = "volatile"
  }
}
$pm = $preset[$Mode]
if ($BaseConfig -eq "") { $BaseConfig = $pm.BaseConfig }
if ($Lb -eq "") { $Lb = $pm.Lb }
if ($Efi -eq "") { $Efi = $pm.Efi }
if ($Master -eq "") { $Master = $pm.Master }
if ($StopMarker -eq "") { $StopMarker = $pm.StopMarker }
$firmwareMaster = $pm.FirmwareMaster
if ($DiskMode -eq "auto") { $DiskMode = $pm.DiskMode }

$baseCfgPath = Join-Path $script:ParBoch $BaseConfig
if (-not (Test-Path $baseCfgPath)) { throw "base config not found: $baseCfgPath" }
$baseText = Get-Content $baseCfgPath -Raw

# ---------------------------------------------------------------------------
# Preflight: build, foreign bochs, tag claim.  Refuse loudly and early.
# ---------------------------------------------------------------------------
if (-not $SkipBuildCheck) { Assert-ParNoBuild }

if (-not $AllowForeignBochs) {
    $foreign = @(Get-ParForeignBochsProcesses)
    if ($foreign.Count -gt 0) {
        $d = ($foreign | ForEach-Object { "pid=$($_.ProcessId) cfg=$($_.Config)" }) -join "; "
        throw "refusing to start: a foreign bochs is running ($($foreign.Count)): $d"
    }
}

$tagClaim = $null
try {
    $tagClaim = Enter-ParTagClaim -Tag $Tag -Force:$Force
} catch {
    throw "tag preflight failed: $($_.Exception.Message)"
}

$imgClaim = $null
$copiedDisk = ""
$exitCode = 3
$bochsProc = $null
$kdProc = $null
$stopReason = ""
$evidenceOk = $false

try {
    # -----------------------------------------------------------------------
    # Disk image strategy
    # -----------------------------------------------------------------------
    $diskImage = ""
    $bochsDiskMode = ""
    if ($Master -ne "") {
        $masterPath = Join-Path $script:ParBoch $Master
        if (-not (Test-Path $masterPath)) { throw "master image not found: $masterPath" }
        if ($DiskMode -eq "auto") { $DiskMode = $pm.DiskMode }
        if ($DiskMode -eq "none") { throw "-Master given but -DiskMode none" }
        if ($DiskMode -eq "flat") {
            # writable in place: only safe if nobody else can be using it
            if (-not $Force) { throw "refusing -DiskMode flat on a shared master; use volatile (default) or copy" }
            $diskImage = $masterPath
            $bochsDiskMode = "flat"
            $imgClaim = Enter-ParImageClaim -ImagePath $masterPath -Tag $Tag -Mode "writable"
        } elseif ($DiskMode -eq "copy") {
            $freeGB = Get-ParFreeGB
            $needGB = [Math]::Round((Get-Item $masterPath).Length / 1GB, 2) + 1.0
            if ($freeGB -lt $needGB) { throw "not enough free space for a private copy: need ~$needGB GB, have $freeGB GB" }
            $imgClaim = Enter-ParImageClaim -ImagePath $masterPath -Tag $Tag -Mode "writable"
            $copiedDisk = Join-Path $paths.par ((Split-Path $masterPath -Leaf) -replace '\.img$', "_$Tag.img")
            Copy-Item $masterPath $copiedDisk -Force
            $diskImage = $copiedDisk
            $bochsDiskMode = "flat"
        } elseif ($DiskMode -eq "volatile" -or $DiskMode -eq "undoable") {
            if ((Get-ParFreeGB) -lt 3.0) { throw "not enough free space for a volatile journal: have $(Get-ParFreeGB) GB, need >= 3 GB" }
            $imgClaim = Enter-ParImageClaim -ImagePath $masterPath -Tag $Tag -Mode "volatile"
            $null = Remove-ParStaleLock $masterPath
            $diskImage = $masterPath
            $bochsDiskMode = "volatile"
        } else {
            throw "unknown -DiskMode '$DiskMode' (auto|volatile|undoable|copy|flat|none)"
        }
    }

    # -----------------------------------------------------------------------
    # Private firmware / flash copies (shared flash_data would corrupt both)
    # -----------------------------------------------------------------------
    $romImage = ""; $flashImage = ""
    if ($firmwareMaster -ne "") {
        $fm = Join-Path $script:ParBoch $firmwareMaster
        if (-not (Test-Path $fm)) { throw "firmware master not found: $fm" }
        Copy-Item $fm $paths.ovmf -Force
        Copy-Item (Join-Path $script:ParBoch "flash_z_master.fd") $paths.flash -Force
        $romImage = $paths.ovmf
        $flashImage = $paths.flash
    }

    # -----------------------------------------------------------------------
    # Config: every writable path comes from the tag
    # -----------------------------------------------------------------------
    $usePipe = $Kd -or ($baseText -match '(?m)^\s*com1\s*:.*pipe-server')
    if ($usePipe -and $NoKdClient) {
        throw "pipe-server COM1 blocks in ConnectNamedPipe until a client attaches; -NoKdClient cannot work with -Kd"
    }
    Write-ParConfig -BaseConfig $baseCfgPath -OutConfig $paths.cfg -Paths $paths `
        -RomImage $romImage -FlashImage $flashImage `
        -DiskImage $diskImage -DiskMode $bochsDiskMode `
        -Com1Mode $(if ($usePipe) { "pipe" } else { "file" }) -CpuCount $CpuCount | Out-Null

    foreach ($f in @($paths.com1, $paths.com2, $paths.runLog, $paths.metaTxt, $paths.vgaTxt,
                     $paths.vgaRgb, $paths.dbgLog, $paths.rcFile, $paths.ring)) {
        Remove-Item $f -ErrorAction SilentlyContinue
    }
    New-Item -ItemType File -Path $paths.key -Force | Out-Null

    # -----------------------------------------------------------------------
    # Input provenance (read-only inputs must never change under us)
    # -----------------------------------------------------------------------
    $lbPath = if ($Lb -ne "") { Join-Path $script:ParBoch $Lb } else { "" }
    if ($lbPath -ne "" -and -not (Test-Path $lbPath)) { throw "container not found: $lbPath" }
    $masterShaBefore = if ($Master -ne "") { Get-ParSha256 (Join-Path $script:ParBoch $Master) } else { "" }
    $lbShaBefore = Get-ParSha256 $lbPath
    $efiSha = Get-ParSha256 (Join-Path $script:ParBoch $Efi)
    $baseCfgSha = Get-ParSha256 $baseCfgPath

    # -----------------------------------------------------------------------
    # Environment: every channel is a per-process value, never a fixed name
    # -----------------------------------------------------------------------
    $env:BX_VGA_DUMP = $paths.vgaTxt
    $env:BX_KEYINJECT = $paths.key
    if ($Frames) {
        if ($Geom -notmatch '^(\d+)x(\d+)x(\d+),(0x[0-9A-Fa-f]+)$') {
            throw "Geom must be <w>x<h>x<bpp>,0x<lfb> -- got '$Geom'"
        }
        $imgW = [int]$Matches[1]; $imgH = [int]$Matches[2]; $imgBpp = [int]$Matches[3]
        $expectedBytes = $imgW * $imgH * ($imgBpp / 8)
        # BOTH are required: without BX_VGA_GEOM the instrumented Bochs writes nothing
        $env:BX_VGA_RGB = $paths.vgaRgb
        $env:BX_VGA_GEOM = $Geom
        Remove-Item $paths.vgaRgb -ErrorAction SilentlyContinue
    } else {
        $expectedBytes = 0
        Remove-Item Env:BX_VGA_RGB -ErrorAction SilentlyContinue
        Remove-Item Env:BX_VGA_GEOM -ErrorAction SilentlyContinue
    }
    if ($lbPath -ne "") { $env:BX_LOADFILE = $lbPath } else { Remove-Item Env:BX_LOADFILE -ErrorAction SilentlyContinue }
    if ($ringActive) {
        # The guest announces the real base/size itself; a legacy -RingAddr
        # adds the fixed pre-announcement form.  The path is per-instance.
        if ($RingAddr -ne "") {
            $env:BX_LOG_RING = "$RingAddr,$('0x{0:X}' -f $RingSize),$($paths.ring)"
        } else {
            $env:BX_LOG_RING = $paths.ring
        }
    } else {
        Remove-Item Env:BX_LOG_RING -ErrorAction SilentlyContinue
    }
    Remove-Item Env:BX_TRACE -ErrorAction SilentlyContinue
    Remove-Item Env:BX_MEMDUMP -ErrorAction SilentlyContinue

    $com1Evidence = if ($usePipe) { Join-Path $paths.kdOut "serial.log" } else { $paths.com1 }
    $markers = @($StopMarker -split ',' | Where-Object { $_ -ne "" })

    $startedUtc = (Get-Date).ToString("o")
    $overlapAtStart = @(Get-ParBochsProcesses).Count

    # -----------------------------------------------------------------------
    # KD client first: Bochs blocks in ConnectNamedPipe until a client attaches
    # -----------------------------------------------------------------------
    if ($usePipe) {
        New-Item -ItemType Directory -Force -Path $paths.kdOut | Out-Null
        Get-ChildItem $paths.kdOut -File -ErrorAction SilentlyContinue | Remove-Item -Force
        $stale = @(Get-ParKdClientProcesses | Where-Object { $_.CommandLine -match [regex]::Escape($paths.pipe) })
        if ($stale.Count -gt 0) {
            throw "a kd_ack client is already waiting on $($paths.pipe) (pid=$($stale[0].ProcessId)); refusing to race it"
        }
        $clientSeconds = if ($KdClientSeconds -gt 0) { $KdClientSeconds } else { $Seconds + 120 }
        $kdArgs = @(
            ('"' + (Join-Path $script:ParRoot "tools\kd_cpuprobe.py") + '"'),
            "--pipe", ('"' + $paths.pipe + '"'),
            "--tag", $Tag,
            "--out", ('"' + $paths.kdOut + '"'),
            "--seconds", "$clientSeconds", "--every", "240", "--late", "$KdLate"
        ) -join " "
        $kdProc = Start-Process -FilePath $py -ArgumentList $kdArgs -PassThru -WindowStyle Hidden `
            -RedirectStandardOutput (Join-Path $paths.kdOut "client.stdout.txt") `
            -RedirectStandardError (Join-Path $paths.kdOut "client.stderr.txt")
        Start-Sleep -Milliseconds 400
    }

    # -----------------------------------------------------------------------
    # Bochs
    # -----------------------------------------------------------------------
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $bochsExe
    $argLine = '-q -f "' + $paths.cfg + '"'
    if ($BochsDebugger) {
        if (Test-Path $paths.rcFile) { $argLine += ' -rc "' + $paths.rcFile + '"' }
        $argLine += ' -debugger -dbglog "' + $paths.dbgLog + '"'
    }
    $psi.Arguments = $argLine
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    if ($BochsDebugger) { $psi.RedirectStandardInput = $true }
    $bochsProc = [System.Diagnostics.Process]::Start($psi)
    $bochsPid = $bochsProc.Id
    if ($BochsDebugger) { try { $bochsProc.StandardInput.Close() } catch {} }

    $maxLogB = [int64]$MaxLogMB * 1MB
    $maxComB = [int64]$MaxComMB * 1MB
    $writes = New-Object System.Collections.Generic.List[string]
    $frameRows = New-Object System.Collections.Generic.List[string]
    $writes.Add("write_idx,wall_s,utc,raw_sha256")
    $frameRows.Add("frame,wall_s,utc,raw_sha256,png_sha256,writes_seen,raw_file,png_file")
    $stored = New-Object System.Collections.Generic.List[string]   # raw frame files kept
    $nWrites = 0; $nFrames = 0; $nStored = 0
    $lastMtime = 0L; $lastHash = ""; $lastStoredHash = ""
    $lastFrameSec = $null; $lastFrameRaw = ""
    $lastHeartbeat = 0.0
    $lastGrowth = 0.0; $lastSize = 0L
    $lastDiskCheck = 0.0
    $lastCom1Size = -1L
    $lastRingSize = -1L
    $lastCom1Read = -1.0
    $suspendSeen = $false; $suspendAt = 0.0

    while ($true) {
        if ($bochsProc.HasExited) { $stopReason = "process-exited"; break }
        $el = $sw.Elapsed.TotalSeconds
        if ($el -ge $Seconds) { $stopReason = "budget"; break }
        Start-Sleep -Milliseconds 150

        $s = 0L
        foreach ($f in @($paths.com1, $paths.com2, $paths.log, $com1Evidence, $paths.ring)) {
            if (Test-Path $f) { $s += (Get-Item $f).Length }
        }
        if ($s -ne $lastSize) { $lastSize = $s; $lastGrowth = $el }

        # every log is bounded: a runaway log stops the run, never the disk
        if ((Test-Path $paths.log) -and ((Get-Item $paths.log).Length -gt $maxLogB)) { $stopReason = "log-cap"; break }
        foreach ($f in @($paths.com1, $paths.com2, $com1Evidence, $paths.ring)) {
            if ((Test-Path $f) -and ((Get-Item $f).Length -gt $maxComB)) { $stopReason = "com-cap"; break }
        }
        if ($stopReason -ne "") { break }

        # a volatile journal grows with the guest's writes: never let it fill C:
        if (($el - $lastDiskCheck) -ge 20.0) {
            $lastDiskCheck = $el
            if ((Get-ParFreeGB) -lt 1.0) { $stopReason = "disk-low"; break }
        }

        # a captured bugcheck ends the run early (the KD client stopped the guest)
        if ($usePipe -and (Test-Path (Join-Path $paths.kdOut "status.txt"))) {
            $st = Get-Content (Join-Path $paths.kdOut "status.txt") -Raw -ErrorAction SilentlyContinue
            if ($st -and $st -match '^bugcheck') {
                Start-Sleep -Seconds 3
                $stopReason = "kd-bugcheck"
                break
            }
        }

        if ($markers.Count -gt 0 -and ((Test-Path $com1Evidence) -or (Test-Path $paths.ring))) {
            # read the captures only when they grew (and at most ~3x/s): re-reading
            # a 200 KB file every 150 ms steals emulation time from the guest
            # and would make the rig's own wall times incomparable.
            $c1len = if (Test-Path $com1Evidence) { (Get-Item $com1Evidence).Length } else { 0 }
            $rgLen = if (Test-Path $paths.ring) { (Get-Item $paths.ring).Length } else { 0 }
            if ((($c1len -ne $lastCom1Size) -or ($rgLen -ne $lastRingSize)) -and (($el - $lastCom1Read) -ge 0.3)) {
                $lastCom1Size = $c1len
                $lastRingSize = $rgLen
                $lastCom1Read = $el
                $t = (Read-ParText $com1Evidence) + "`n" + (Read-ParText $paths.ring)
                if ($t) {
                    foreach ($m in $markers) { if ($t.Contains($m)) { $stopReason = "marker:$m"; break } }
                    if ($stopReason -ne "") { break }
                    if (-not $suspendSeen -and $t.Contains("S3INIT: writing")) { $suspendSeen = $true; $suspendAt = $el }
                }
            }
        }
        if ($suspendSeen -and $SuspendWindow -gt 0 -and ($el - $suspendAt) -ge $SuspendWindow) {
            $stopReason = "suspend-window"; break
        }
        if ($suspendSeen -and $SuspendWindow -le 0 -and $StallSeconds -gt 0 -and ($el - $lastGrowth) -ge $StallSeconds) {
            $stopReason = "stalled-after-suspend"; break
        }

        if ($Frames) {
            if (Test-Path $paths.vgaRgb) {
                $fi = Get-Item $paths.vgaRgb -ErrorAction SilentlyContinue
                if ($fi -and ($fi.Length -eq $expectedBytes)) {
                    $mt = $fi.LastWriteTimeUtc.Ticks
                    if ($mt -ne $lastMtime) {
                        # accept only a settled write: same size and mtime twice
                        Start-Sleep -Milliseconds 120
                        $fi2 = Get-Item $paths.vgaRgb -ErrorAction SilentlyContinue
                        if ($fi2 -and ($fi2.Length -eq $expectedBytes) -and ($fi2.LastWriteTimeUtc.Ticks -eq $mt)) {
                            $lastMtime = $mt
                            $nWrites++
                            #
                            # v44: BX_VGA_RGB is re-written by Bochs on every
                            # VGA update; hash/copy during a rewrite raises a
                            # sharing violation.  Retry instead of aborting the
                            # arm (the 1 Hz file-lock race).
                            #
                            $rawHash = Get-ParSha256Retry $paths.vgaRgb
                            if ($null -eq $rawHash) {
                                Write-Host ("par[{0}] WARN: VGA hash gave up (file locked); frame skipped" -f $Tag)
                                continue
                            }
                            $wallNow = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
                            $writes.Add(("{0},{1},{2},{3}" -f $nWrites, $wallNow, (Get-Date).ToString("o"), $rawHash))
                            if ($rawHash -ne $lastHash) {
                                $lastHash = $rawHash
                                $nFrames++
                                $stamp = [int][Math]::Round($wallNow)
                                $base = "frame_{0:D3}_{1}s" -f $nFrames, $stamp
                                $rawCopy = Join-Path (Join-Path $paths.art "raw") ($base + ".bin")
                                $store = (($nFrames -le 8) -or (($nFrames % $FrameEvery) -eq 0)) -and ($nStored -lt $MaxFrames)
                                if ($store) {
                                    New-Item -ItemType Directory -Force -Path (Split-Path $rawCopy -Parent) | Out-Null
                                    if (Copy-ParFileRetry $paths.vgaRgb $rawCopy) {
                                        $stored.Add($base)
                                        $nStored++
                                        $lastStoredHash = $rawHash
                                    } else {
                                        Write-Host ("par[{0}] WARN: frame copy gave up (file locked): {1}" -f $Tag, $rawCopy)
                                    }
                                }
                                $lastFrameSec = $wallNow
                                $lastFrameRaw = $rawCopy
                                $frameRows.Add(("{0},{1},{2},{3},{4},{5},{6},{7}" -f
                                    @($nFrames, $wallNow, (Get-Date).ToString("o"), $rawHash, "",
                                      $nWrites, $(if ($store) { $base + ".bin" } else { "" }), "")))
                            }
                        }
                    }
                }
            }
        }

        if (($el - $lastHeartbeat) -ge 20.0) {
            $lastHeartbeat = $el
            $c1 = if (Test-Path $com1Evidence) { (Get-Item $com1Evidence).Length } else { 0 }
            $c2 = if (Test-Path $paths.com2) { (Get-Item $paths.com2).Length } else { 0 }
            "par[$Tag] t={0:N0}s frames={1} writes={2} com1={3} com2={4} log={5}" -f
                @($el, $nFrames, $nWrites, $c1, $c2,
                  $(if (Test-Path $paths.log) { (Get-Item $paths.log).Length } else { 0 }))
        }
    }

    $wall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
    $endedUtc = (Get-Date).ToString("o")

    if (-not $bochsProc.HasExited) { try { $bochsProc.Kill() } catch {}; Start-Sleep -Milliseconds 600 }
    $bochsProc.WaitForExit(5000) | Out-Null
    $bochsExit = if ($bochsProc.HasExited) { $bochsProc.ExitCode } else { "unknown" }

    # stop the KD client, but let it flush its last status first
    if ($kdProc) {
        Start-Sleep -Milliseconds 300
        if (-not $kdProc.HasExited) { try { $kdProc.Kill() } catch {} }
        $kdProc.WaitForExit(5000) | Out-Null
    }

    # -----------------------------------------------------------------------
    # Evidence: copy immediately into symbols\kd\<tag>\, before anything else
    # -----------------------------------------------------------------------
    New-Item -ItemType Directory -Force -Path $paths.art | Out-Null
    New-Item -ItemType Directory -Force -Path (Join-Path $paths.art "raw") | Out-Null
    # the final distinct frame is always kept: crash_detect scores the last frame
    if ($lastHash -ne "" -and $lastHash -ne $lastStoredHash) {
        $stamp = [int][Math]::Round($lastFrameSec)
        $base = "frame_{0:D3}_{1}s_final" -f $nFrames, $stamp
        $finalCopy = Join-Path (Join-Path $paths.art "raw") ($base + ".bin")
        if (Copy-ParFileRetry $paths.vgaRgb $finalCopy) {
            $stored.Add("$base|final")
            $lastFrameRaw = $finalCopy
            $lastStoredHash = $lastHash
            $frameRows.Add(("{0},{1},{2},{3},{4},{5},{6},{7}" -f
                @($nFrames, $lastFrameSec, (Get-Date).ToString("o"), $lastHash, "", $nWrites, ($base + ".bin"), "")))
        } else {
            Write-Host ("par[{0}] WARN: final frame copy gave up (file locked): {1}" -f $Tag, $finalCopy)
        }
    }

    Write-Host "[phase] bochs stopped; copying evidence"
    $copied = @(Copy-ParEvidence -Tag $Tag -Paths $paths -Extra @($paths.vgaRgb, $paths.ring))
    if ($usePipe -and (Test-Path $paths.kdOut)) {
        $kdDest = Join-Path $paths.art "kdclient"
        New-Item -ItemType Directory -Force -Path $kdDest | Out-Null
        Copy-Item (Join-Path $paths.kdOut "*") $kdDest -Force -ErrorAction SilentlyContinue
        $copied += @(Get-ChildItem $kdDest -File | ForEach-Object { $_.FullName })
    }
    $writes | Set-Content (Join-Path $paths.art "writes_$Tag.csv") -Encoding ASCII
    $frameRows | Set-Content (Join-Path $paths.art "frames_$Tag.csv") -Encoding ASCII
    $evidenceOk = $true

    # -----------------------------------------------------------------------
    # Guest metrics (the A/B-safe numbers) + isolation proof
    # -----------------------------------------------------------------------
    $evidenceCom1 = if ($usePipe) { Join-Path $paths.art "kdclient\serial.log" } else { Join-Path $paths.art (Split-Path $paths.com1 -Leaf) }
    $metrics = Get-ParGuestMetrics -Com1 $evidenceCom1 -Com2 (Join-Path $paths.art (Split-Path $paths.com2 -Leaf)) `
                                   -Log (Join-Path $paths.art (Split-Path $paths.log -Leaf)) `
                                   -Ring (Join-Path $paths.art (Split-Path $paths.ring -Leaf))
    Write-Host "[phase] evidence copied; computing guest metrics"
    $masterShaAfter = if ($Master -ne "") { Get-ParSha256 (Join-Path $script:ParBoch $Master) } else { "" }
    $lbShaAfter = Get-ParSha256 $lbPath
    $journalLeft = @(Get-ChildItem $paths.par -Filter ("vol_" + $Tag + ".*") -ErrorAction SilentlyContinue |
                     ForEach-Object { $_.Name })

    # KD client evidence
    $kdInfo = [ordered]@{ pipe = $paths.pipe; client_pid = $null; packets = 0; acks = 0; continues = 0
                          file_io = 0; attach_s = $null; status = ""; connected_line = "" }
    if ($usePipe -and $kdProc) {
        $kdInfo.client_pid = $kdProc.Id
        $evPath = Join-Path $paths.art "kdclient\kd_events.txt"
        $stPath = Join-Path $paths.art "kdclient\status.txt"
        if (Test-Path $stPath) {
            $stLines = @(Get-Content $stPath)
            $kdInfo.status = $stLines[0]
            if ($stLines.Count -gt 1 -and $stLines[1] -match 'packets=(\d+) acks=(\d+) continues=(\d+)') {
                $kdInfo.packets = [int]$Matches[1]; $kdInfo.acks = [int]$Matches[2]; $kdInfo.continues = [int]$Matches[3]
            }
        }
        if (Test-Path $evPath) {
            foreach ($ln in Get-Content $evPath) {
                if ($ln -match 'connected to COM1 (.+)$') { $kdInfo.connected_line = $Matches[1].Trim() }
                if ($ln -match '^\s*\[\s*([0-9.]+)\]\s+<-\s+STATE_CHANGE64' -and $null -eq $kdInfo.attach_s) {
                    $kdInfo.attach_s = [double]$Matches[1]
                }
                if ($ln -match 'FILE_IO reply') { $kdInfo.file_io++ }
            }
        }
    } elseif ($usePipe) {
        $stPath = Join-Path $paths.art "kdclient\status.txt"
        if (Test-Path $stPath) { $kdInfo.status = (Get-Content $stPath)[0] }
    }

    # -----------------------------------------------------------------------
    # Crash scoring (content-aware) -- frames live in symbols\kd\<tag>\
    # -----------------------------------------------------------------------
    $crashLine = ""
    if ($Frames) {
        # crash_detect reads geom + the run clock from vgacap_<tag>.meta.txt so
        # it can prove the last frame "changed and then stopped changing".
        @(
            "tag            = $Tag",
            "geom           = $Geom",
            "expected_bytes = $expectedBytes",
            "wall_s         = $wall",
            "frames         = $nFrames",
            "writes         = $nWrites",
            "stopReason     = $stopReason",
            "config         = $paths.cfg",
            "outdir         = $paths.art"
        ) | Set-Content (Join-Path $paths.art "vgacap_$Tag.meta.txt") -Encoding ASCII
        try {
            $crashLine = (& $py (Join-Path $script:ParRoot "tools\crash_detect.py") --run $paths.art --line 2>&1) -join " "
        } catch { $crashLine = "detector-error: " + $_.Exception.Message }
    }
    $crashVerdict = if ($crashLine -match '^(CRASH|CLEAN|UNKNOWN)') { $Matches[1] } elseif ($Frames) { "UNKNOWN" } else { "n/a" }
    Write-Host "[phase] crash scoring done: $crashVerdict ($crashLine)"

    # build the KD one-liner without nested quotes inside an interpolated string
    $kdLine = "(none)"
    if ($usePipe) {
        $kdLine = "pid=$($kdInfo.client_pid) connected=$($kdInfo.connected_line) " +
                  "packets=$($kdInfo.packets) acks=$($kdInfo.acks) continues=$($kdInfo.continues) " +
                  "file_io=$($kdInfo.file_io) attach_s=$($kdInfo.attach_s) status=$($kdInfo.status)"
    }

    # -----------------------------------------------------------------------
    # Records.  Timing semantics are printed with the numbers on purpose.
    # -----------------------------------------------------------------------
    $contended = ($overlapAtStart -gt 0) -or ($PoolId -ne "")
    $result = [ordered]@{
        tag = $Tag; mode = $Mode; pool_id = $PoolId; slot = $Slot
        startedUtc = $startedUtc; endedUtc = $endedUtc
        wall_s = $wall; budget_s = $Seconds; stop_reason = $stopReason
        bochs_exit = $bochsExit; bochs_pid = $bochsPid
        contended = [bool]$contended
        overlap_at_start = $overlapAtStart
        timing_note = ("wall_s is a CONTENDED wall clock when contended=true. It is NOT comparable " +
                       "between arms or against a serial run: use guest_uptime_s, exit_count and the " +
                       "KAT/marker counts for A/B.")
        guest = $metrics
        kd = $kdInfo
        disk = [ordered]@{
            master = $Master; mode = $DiskMode; bochs_mode = $bochsDiskMode
            private_copy = $copiedDisk
            sha256_before = $masterShaBefore; sha256_after = $masterShaAfter
            unchanged = ($Master -eq "" -or ($masterShaBefore -eq $masterShaAfter))
            journal_leftover = @($journalLeft)
        }
        inputs = [ordered]@{
            base_config = $BaseConfig; base_config_sha256 = $baseCfgSha
            container = $Lb; container_sha256 = $lbShaBefore
            container_unchanged = ($lbShaBefore -eq $lbShaAfter)
            efi = $Efi; efi_sha256 = $efiSha
            bochs = $bochsExe; bochs_sha256 = $bochsSha
            ring_addr = $(if ($ringActive) { $RingAddr } else { "" })
            ring_size = $(if ($ringActive) { $RingSize } else { 0 })
            transport = $(if ($ringActive) { "memory-ring" } else { "serial" })
            firmware_master = $firmwareMaster
            geometry = $(if ($Frames) { $Geom } else { "" })
            vga_expected_bytes = $expectedBytes
        }
        resources = [ordered]@{
            config = $paths.cfg; log = $paths.log
            com1 = $(if ($usePipe) { $paths.pipe } else { $paths.com1 })
            com2 = $paths.com2; kd_pipe = $(if ($usePipe) { $paths.pipe } else { "" })
            ring = $(if ($ringActive) { $paths.ring } else { "" })
            vga_rgb = $(if ($Frames) { $paths.vgaRgb } else { "" })
            vga_text = $paths.vgaTxt; key_inject = $paths.key
            journal = $(if ($bochsDiskMode -eq "volatile") { $paths.journal + ".XXXXXX" } else { "" })
        }
        frames = [ordered]@{ writes = $nWrites; distinct = $nFrames; stored = $nStored
                             max_frames = $MaxFrames; crash_verdict = $crashVerdict; crash_line = $crashLine }
        evidence_dir = $paths.art
        # No WMI in the post-run path: Get-CimInstance Win32_* can block for
        # minutes while the guests are torn down (it did, after the WinPE/KD
        # runs), and it is not needed -- ProcessorCount and the drive free
        # space are cheap and deterministic.
        host = [ordered]@{ logical_cpus = [Environment]::ProcessorCount
                           free_gb = (Get-ParFreeGB) }
    }
    Write-Host "[phase] writing RESULT.json"
    $result | ConvertTo-Json -Depth 8 | Set-Content (Join-Path $paths.art "RESULT.json") -Encoding ASCII

    $lines = @(
        "tag            = $Tag",
        "mode           = $Mode",
        "pool           = $PoolId  slot=$Slot  overlap_at_start=$overlapAtStart",
        "startedUtc     = $startedUtc",
        "endedUtc       = $endedUtc",
        "wall_s         = $wall",
        "budget_s       = $Seconds",
        "stop_reason    = $stopReason",
        "bochs_exit     = $bochsExit",
        "--- guest progress (use THESE for A/B, not wall_s) ---",
        "guest_uptime_s = $($metrics.guest_uptime_s)",
        "exit_count     = $($metrics.exit_count)",
        "kat            = $($metrics.kat_pass)/$($metrics.kat_fail)",
        "cpus_detected  = $($metrics.cpus_detected)",
        "run_init       = $($metrics.run_init)",
        "s3init_wake_ok = $($metrics.s3init_wake_ok)",
        "s3init_fail    = $($metrics.s3init_fail)",
        "--- isolation ---",
        "disk_master    = $Master  mode=$DiskMode/$bochsDiskMode",
        "disk_unchanged = $($result.disk.unchanged)  before=$masterShaBefore after=$masterShaAfter",
        "volatile_line  = $($metrics.volatile_line)",
        "container      = $Lb  unchanged=$($result.inputs.container_unchanged)",
        "com1           = $(if ($usePipe) { $paths.pipe } else { $paths.com1 })  sha=$($metrics.com1_sha256)",
        "com2           = $($paths.com2)  sha=$($metrics.com2_sha256)",
        "ring           = $($paths.ring)  bytes=$($metrics.ring_bytes) sha=$($metrics.ring_sha256)",
        "ring_health    = active=$($metrics.ring_active) fallback=$($metrics.ring_fallback) markers=$($metrics.ring_marker_lines) drop_lines=$($metrics.ring_drop_lines) skip_lines=$($metrics.ring_skip_lines) bad_lines=$($metrics.ring_bad_lines) resync=$($metrics.ring_resync) rearm=$($metrics.ring_rearm)",
        "bochs          = $bochsExe  sha=$bochsSha",
        "kd_pipe        = $(if ($usePipe) { $paths.pipe } else { '(none)' })",
        "kd_client      = $kdLine",
        "--- frames ---",
        "frames         = writes=$nWrites distinct=$nFrames stored=$nStored",
        "crash_verdict  = $crashVerdict  ($crashLine)",
        "--- timing semantics ---",
        "timing_note    = wall_s is CONTENDED ($contended); NOT comparable across arms. Compare guest_uptime_s/exit_count/KAT.",
        "evidence       = $($paths.art)"
    )
    $lines | Set-Content (Join-Path $paths.art "RUN.txt") -Encoding ASCII
    Write-ParManifest -Dir $paths.art | Out-Null
    $lines | ForEach-Object { Write-Host $_ }

    $exitCode = 0
    if ($Master -ne "" -and -not $result.disk.unchanged) { Write-Host "!! the master image changed during the run -- volatile did not hold"; $exitCode = 4 }
    if ($lbPath -ne "" -and -not $result.inputs.container_unchanged) { Write-Host "!! the container changed during the run"; $exitCode = 4 }
} finally {
    if ($bochsProc -and -not $bochsProc.HasExited) { try { $bochsProc.Kill() } catch {} }
    if ($kdProc -and -not $kdProc.HasExited) { try { $kdProc.Kill() } catch {} }
    if ($tagClaim) { Exit-ParTagClaim -ClaimPath $tagClaim -Tag $Tag }
    if ($imgClaim) { Exit-ParImageClaim -ClaimPath $imgClaim -Tag $Tag }

    # The evidence now lives in symbols\kd\<tag>\.  Remove this instance's
    # transient files so bochstest\ never accumulates a second copy that can be
    # mistaken for live state (and so a later run cannot see a stale file).
    if ($evidenceOk) {
        foreach ($f in @($paths.com1, $paths.com2, $paths.log, $paths.cfg, $paths.vgaTxt,
                         $paths.vgaRgb, $paths.key, $paths.dbgLog, $paths.runLog, $paths.metaTxt,
                         $paths.ovmf, $paths.flash, $paths.ring)) {
            Remove-Item $f -Force -ErrorAction SilentlyContinue
        }
        foreach ($f in @(Get-ChildItem $paths.par -Filter ("vol_" + $Tag + ".*") -ErrorAction SilentlyContinue)) {
            Remove-Item $f.FullName -Force -ErrorAction SilentlyContinue
        }
        if ($copiedDisk -ne "") { Remove-Item $copiedDisk -Force -ErrorAction SilentlyContinue }
    }
    Write-ParExitRecord -PoolId $PoolId -Tag $Tag -Code $exitCode -Reason $stopReason
}

exit $exitCode
