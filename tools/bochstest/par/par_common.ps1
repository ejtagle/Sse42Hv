# par_common.ps1 -- shared helpers for the PARALLEL Bochs rig (test infrastructure only).
#
# Dot-source this file from run_par.ps1 / launch_par.ps1.  It defines functions
# only; it never runs a guest and never touches driver code.
#
# The one idea behind all of it: a rig instance is fully described by its TAG.
# Every writable resource (config, log, COM files, KD pipe, VGA frame file, key
# injection file, firmware/flash copies, journal) is derived from that tag, so
# two instances can never name the same object.  Read-only inputs (the master
# disk images, the container, the VGA BIOS) are shared and hashed.

$script:ParRoot    = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$script:ParBoch    = Join-Path $script:ParRoot "bochstest"
$script:ParDir     = Join-Path $script:ParBoch "par"
$script:ParClaims  = Join-Path $script:ParDir "claims"
$script:ParPool    = Join-Path $script:ParDir "pool"
$script:ParArtRoot = Join-Path $script:ParRoot "symbols\kd"
$script:ParBochs   = Join-Path $script:ParRoot "edkenv\Bochs\bochs\obj-release\bochs.exe"
$script:ParTagRx   = '^[A-Za-z0-9][A-Za-z0-9_]{0,39}$'

# Bochs keeps the COM capture open for writing; a plain ReadAllText opens with
# FileShare.Read only and fails with a sharing violation.  Always read through
# this helper (FileShare.ReadWrite), both live and after the run.
function Read-ParText {
    param([string]$Path)
    if (-not $Path -or -not (Test-Path $Path)) { return "" }
    $fs = $null; $sr = $null
    try {
        $fs = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
        $sr = New-Object System.IO.StreamReader($fs)
        return $sr.ReadToEnd()
    } catch {
        return ""
    } finally {
        if ($sr) { $sr.Close() }
        if ($fs) { $fs.Close() }
    }
}

function Get-ParPython {
    $cands = @(
        "C:\Users\ejtagle\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe",
        "C:\Python312\python.exe"
    )
    foreach ($c in $cands) {
        if (Test-Path $c) { return $c }
    }
    throw "no python interpreter found"
}

function Initialize-ParDirs {
    foreach ($d in @($script:ParDir, $script:ParClaims, $script:ParPool, $script:ParArtRoot)) {
        New-Item -ItemType Directory -Force -Path $d | Out-Null
    }
}

function Assert-ParTag {
    param([Parameter(Mandatory = $true)][string]$Tag)
    if ($Tag -notmatch $script:ParTagRx) {
        throw "invalid tag '$Tag': use 1-40 chars of [A-Za-z0-9_], starting with a letter/digit"
    }
}

function Get-ParPaths {
    param([Parameter(Mandatory = $true)][string]$Tag)
    Assert-ParTag $Tag
    $par = $script:ParDir
    return [ordered]@{
        tag     = $Tag
        par     = $par
        # --- per-instance writable files, ALL derived from the tag -----------
        cfg     = Join-Path $par "bc_$Tag.txt"
        log     = Join-Path $par "bochs_$Tag.log"
        com1    = Join-Path $par "com1_$Tag.out"
        com2    = Join-Path $par "com2_$Tag.out"
        # Hypervisor debug-log ring capture (BX_LOG_RING).  Only produced when
        # the run passes -RingAddr; empty otherwise.  Tag-derived like every
        # other writable path, so parallel ring instances cannot collide.
        ring    = Join-Path $par "ring_$Tag.txt"
        vgaTxt  = Join-Path $par "vga_$Tag.txt"
        vgaRgb  = Join-Path $par "vga_rgb_$Tag.bin"
        key     = Join-Path $par "key_$Tag.txt"
        dbgLog  = Join-Path $par "dbg_$Tag.log"
        rcFile  = Join-Path $par "rc_$Tag.txt"
        ovmf    = Join-Path $par "OVMF_$Tag.fd"
        flash   = Join-Path $par "flash_$Tag.fd"
        journal = Join-Path $par "vol_$Tag"
        runLog  = Join-Path $par "run_$Tag.out"
        metaTxt = Join-Path $par "run_$Tag.meta.txt"
        # --- claims ----------------------------------------------------------
        tagClaim = Join-Path $script:ParClaims "tag_$Tag.json"
        # --- evidence (never in bochstest\) ----------------------------------
        art      = Join-Path $script:ParArtRoot $Tag
        result   = Join-Path $script:ParArtRoot "$Tag\RESULT.json"
        kdOut    = Join-Path $script:ParArtRoot "$Tag\kdclient"
        # --- private channel names ------------------------------------------
        pipe     = "\\.\pipe\kdcom1_$Tag"
    }
}

function Get-ParImageClaimPath {
    param([Parameter(Mandatory = $true)][string]$BaseName)
    return (Join-Path $script:ParClaims ("img_" + ($BaseName -replace '[^A-Za-z0-9_.-]', '_') + ".json"))
}

function Get-ParSha256 {
    param([string]$Path)
    if (-not $Path -or -not (Test-Path $Path)) { return "" }
    return (Get-FileHash $Path -Algorithm SHA256).Hash
}

# ---------------------------------------------------------------------------
# VGA frame-capture races (v44).  The instrumented Bochs rewrites BX_VGA_RGB on
# every VGA update; a Get-FileHash / Copy-Item that lands in the middle of a
# rewrite gets ERROR_SHARING_VIOLATION and, under
# $ErrorActionPreference = "Stop", used to kill the whole arm: the "1 Hz
# VGA file-lock copy race".  The writer is done in microseconds, so retry a
# handful of times and let the caller decide what to do only if every attempt
# fails.  Copy-ParFileRetry returns TRUE/FALSE; Get-ParSha256Retry returns the
# hash or $null (never throws).
# ---------------------------------------------------------------------------
function Copy-ParFileRetry {
    param([string]$Source, [string]$Destination, [int]$Attempts = 12)
    for ($i = 1; $i -le $Attempts; $i++) {
        try { Copy-Item $Source $Destination -Force -ErrorAction Stop; return $true }
        catch { Start-Sleep -Milliseconds 150 }
    }
    return $false
}

function Get-ParSha256Retry {
    param([string]$Path, [int]$Attempts = 12)
    for ($i = 1; $i -le $Attempts; $i++) {
        try { return (Get-ParSha256 $Path) }
        catch { Start-Sleep -Milliseconds 150 }
    }
    return $null
}

# WMI/CIM notes: Get-CimInstance Win32_Process is the only way to read a
# command line, but a CIM call can block for minutes while Bochs guests are
# being torn down (it did, twice in this session).  Every poller therefore
# answers the common "nothing is running" case with Get-Process, which is a
# plain syscall, and only pays for CIM when a candidate actually exists.
function Get-ParBochsProcessNames {
    # The serial transport runs the shared obj-release\bochs.exe; the ring
    # transport runs obj-release\bochs-logring.exe.  A leftover instance of
    # either must be visible to the "a rig is already running" gates.
    return @('bochs', 'bochs-logring')
}

function Get-ParBochsProcesses {
    $live = @()
    foreach ($n in (Get-ParBochsProcessNames)) {
        $live += @(Get-Process -Name $n -ErrorAction SilentlyContinue)
    }
    if ($live.Count -eq 0) { return @() }
    return @(Get-CimInstance Win32_Process -Filter "Name='bochs.exe' OR Name='bochs-logring.exe'" -ErrorAction SilentlyContinue)
}

function Get-ParKdClientProcesses {
    $live = @(Get-Process -Name python -ErrorAction SilentlyContinue)
    if ($live.Count -eq 0) { return @() }
    $all = @(Get-CimInstance Win32_Process -Filter "Name='python.exe'" -ErrorAction SilentlyContinue)
    return @($all | Where-Object { $_.CommandLine -and ($_.CommandLine -match 'kd_ack\.py') })
}

function Test-ParPidAlive {
    param([int]$ProcessId)
    if ($ProcessId -le 0) { return $false }
    return $null -ne (Get-Process -Id $ProcessId -ErrorAction SilentlyContinue)
}

# Compilers / build drivers.  Any of these means a build is in progress and a
# Bochs run must not start: the rig measures guest progress, and a contended
# CPU during a build would silently corrupt every timing conclusion.
function Get-ParBuildProcesses {
    $compilers = @('cl.exe', 'clang.exe', 'clang-cl.exe', 'link.exe', 'nmake.exe',
                   'msbuild.exe', 'GenFw.exe', 'iasl.exe', 'iasl-std.exe')
    # fast, WMI-free presence check
    $live = @()
    foreach ($n in $compilers) { $live += @(Get-Process -Name ($n -replace '\.exe$', '') -ErrorAction SilentlyContinue) }
    $live += @(Get-Process -Name python -ErrorAction SilentlyContinue)
    if ($live.Count -eq 0) { return @() }
    $hits = @()
    foreach ($n in $compilers) {
        $hits += @(Get-CimInstance Win32_Process -Filter ("Name='" + $n + "'") -ErrorAction SilentlyContinue)
    }
    $pys = @(Get-CimInstance Win32_Process -Filter "Name='python.exe'" -ErrorAction SilentlyContinue)
    foreach ($p in $pys) {
        if ($p.CommandLine -and $p.CommandLine -match 'build\.py|BaseTools') { $hits += $p }
    }
    return @($hits)
}

function Assert-ParNoBuild {
    $b = @(Get-ParBuildProcesses)
    if ($b.Count -gt 0) {
        $desc = ($b | ForEach-Object {
            $c = if ($_.CommandLine) { $_.CommandLine } else { "" }
            if ($c.Length -gt 90) { $c = $c.Substring(0, 90) + "..." }
            "pid=$($_.ProcessId) $($_.Name) $c"
        }) -join "; "
        throw "refusing to start: a build is running ($($b.Count) process(es)): $desc"
    }
}

# Config file of a running bochs, parsed from its -f argument.
function Get-ParBochsConfig {
    param($Proc)
    if (-not $Proc.CommandLine) { return "" }
    if ($Proc.CommandLine -match '-f\s+"([^"]+)"') { return $Matches[1] }
    if ($Proc.CommandLine -match '-f\s+(\S+)') { return $Matches[1] }
    return ""
}

# Every running bochs whose config references $BaseName (disk image or firmware).
function Get-ParBochsUsersOf {
    param([Parameter(Mandatory = $true)][string]$BaseName)
    $out = @()
    foreach ($p in @(Get-ParBochsProcesses)) {
        $cfg = Get-ParBochsConfig $p
        if ($cfg -and (Test-Path $cfg)) {
            $txt = Get-Content $cfg -Raw -ErrorAction SilentlyContinue
            if ($txt -and ($txt -match [regex]::Escape($BaseName))) {
                $out += [pscustomobject]@{ ProcessId = $p.ProcessId; Config = $cfg; Text = $txt; CommandLine = $p.CommandLine }
            }
        }
    }
    return @($out)
}

# A bochs instance started by THIS package: its config lives under
# bochstest\par\ and its only disk is opened volatile (read-only base).  Those
# may share a base image; anything else may not.
function Test-ParVolatilePeer {
    param($User)
    if (-not $User -or -not $User.Config) { return $false }
    $full = ""
    try { $full = [IO.Path]::GetFullPath($User.Config) } catch { return $false }
    $parFull = [IO.Path]::GetFullPath($script:ParDir)
    if (-not $full.StartsWith($parFull, [StringComparison]::OrdinalIgnoreCase)) { return $false }
    if ($User.Text -match '(?im)^\s*ata\d+-master\s*:.*mode=volatile') { return $true }
    return $false
}


# A base image may be shared by many VOLATILE readers (the base is opened
# O_RDONLY and every write lands in a per-instance redolog).  It may NOT be
# shared with a writable user.  This is the "refuse a second instance on a busy
# container image" gate.
function Test-ParImageBusy {
    param(
        [Parameter(Mandatory = $true)][string]$ImagePath,
        [string]$Mode = 'volatile'
    )
    $leaf = Split-Path $ImagePath -Leaf
    $reasons = @()
    $cf = Get-ParImageClaimPath $leaf
    if (Test-Path $cf) {
        $c = $null
        try { $c = Get-Content $cf -Raw | ConvertFrom-Json } catch { $c = $null }
        if ($null -eq $c) {
            $reasons += "unreadable claim $cf"
        } elseif (-not (Test-ParPidAlive ([int]$c.pid))) {
            Remove-Item $cf -Force -ErrorAction SilentlyContinue
        } elseif ($Mode -ne 'volatile' -or $c.mode -ne 'volatile') {
            $reasons += "image '$leaf' is claimed mode=$($c.mode) by tag=$($c.tag) pid=$($c.pid)"
        }
    }
    foreach ($u in @(Get-ParBochsUsersOf $leaf)) {
        if ($Mode -eq 'volatile' -and (Test-ParVolatilePeer $u)) { continue }
        $reasons += "image '$leaf' is in use by running bochs pid=$($u.ProcessId) config=$($u.Config)"
    }
    return @($reasons)
}

function Enter-ParImageClaim {
    param(
        [Parameter(Mandatory = $true)][string]$ImagePath,
        [Parameter(Mandatory = $true)][string]$Tag,
        [Parameter(Mandatory = $true)][string]$Mode
    )
    $leaf = Split-Path $ImagePath -Leaf
    $cf = Get-ParImageClaimPath $leaf
    $reasons = @(Test-ParImageBusy -ImagePath $ImagePath -Mode $Mode)
    if ($reasons.Count -gt 0) { throw ("image busy: " + ($reasons -join " | ")) }
    $obj = [ordered]@{
        image = $leaf; path = $ImagePath; mode = $Mode; tag = $Tag
        pid = $PID; startedUtc = (Get-Date).ToString("o")
    }
    $obj | ConvertTo-Json | Set-Content -Path $cf -Encoding UTF8
    return $cf
}

function Exit-ParImageClaim {
    param([string]$ClaimPath, [string]$Tag)
    if (-not $ClaimPath -or -not (Test-Path $ClaimPath)) { return }
    $c = $null
    try { $c = Get-Content $ClaimPath -Raw | ConvertFrom-Json } catch { $c = $null }
    # only the owner removes it; a volatile claim may be shared by other tags
    if ($c -and ([int]$c.pid -eq $PID) -and ($c.tag -eq $Tag)) {
        Remove-Item $ClaimPath -Force -ErrorAction SilentlyContinue
    }
}

function Enter-ParTagClaim {
    param([Parameter(Mandatory = $true)][string]$Tag, [switch]$Force)
    $p = Get-ParPaths $Tag
    if (Test-Path $p.tagClaim) {
        $c = $null
        try { $c = Get-Content $p.tagClaim -Raw | ConvertFrom-Json } catch { $c = $null }
        if ($c -and (Test-ParPidAlive ([int]$c.pid))) {
            throw "tag '$Tag' is already claimed by a live runner pid=$($c.pid) (started $($c.startedUtc))"
        }
        Remove-Item $p.tagClaim -Force -ErrorAction SilentlyContinue
    }
    if ((Test-Path $p.result) -and -not $Force) {
        throw "tag collision: '$Tag' already has evidence in $($p.art) (pass -Force to overwrite)"
    }
    $obj = [ordered]@{ tag = $Tag; pid = $PID; startedUtc = (Get-Date).ToString("o") }
    $obj | ConvertTo-Json | Set-Content -Path $p.tagClaim -Encoding UTF8
    return $p.tagClaim
}

function Exit-ParTagClaim {
    param([string]$ClaimPath, [string]$Tag)
    if (-not $ClaimPath -or -not (Test-Path $ClaimPath)) { return }
    $c = $null
    try { $c = Get-Content $ClaimPath -Raw | ConvertFrom-Json } catch { $c = $null }
    if ($c -and ([int]$c.pid -eq $PID) -and ($c.tag -eq $Tag)) {
        Remove-Item $ClaimPath -Force -ErrorAction SilentlyContinue
    }
}

# Bochs leaves "<image>.lock" behind when it is killed.  Removing one blindly is
# what -unlock does, and with two instances alive that can unlock somebody
# else's image.  Only a lock with no live bochs referencing the image is stale.
function Remove-ParStaleLock {
    param([Parameter(Mandatory = $true)][string]$ImagePath)
    $lock = "$ImagePath.lock"
    if (-not (Test-Path $lock)) { return $false }
    $blockers = @(Get-ParBochsUsersOf (Split-Path $ImagePath -Leaf) | Where-Object { -not (Test-ParVolatilePeer $_) })
    if ($blockers.Count -gt 0) {
        throw "image lock '$lock' is held by a running bochs (pid=$($blockers[0].ProcessId)); refusing to unlock"
    }
    Remove-Item $lock -Force
    return $true
}

# ---------------------------------------------------------------------------
# Config rewriting.  Every path that Bochs would write is replaced by the
# tag-derived one; a path that still points into the shared bochstest root is a
# hard error, so a new base config cannot silently reintroduce a collision.
# ---------------------------------------------------------------------------
function Write-ParConfig {
    param(
        [Parameter(Mandatory = $true)][string]$BaseConfig,
        [Parameter(Mandatory = $true)][string]$OutConfig,
        [Parameter(Mandatory = $true)]$Paths,
        [string]$RomImage = "",
        [string]$FlashImage = "",
        [string]$DiskImage = "",
        [string]$DiskMode = "",
        [string]$Com1Mode = "",      # "" = keep file mode, "pipe" = tag-derived pipe
        [int]$CpuCount = 0,
        [switch]$KeepKeyEnv
    )
    if (-not (Test-Path $BaseConfig)) { throw "base config not found: $BaseConfig" }
    $lines = @(Get-Content -LiteralPath $BaseConfig)
    $out = New-Object System.Collections.Generic.List[string]
    $sawRom = $false; $sawCom1 = $false; $sawCom2 = $false; $sawLog = $false; $sawDisk = $false
    $sawCpu = $false

    foreach ($line in $lines) {
        $l = $line
        if ($l -match '^\s*romimage\s*:') {
            $sawRom = $true
            if ($RomImage -ne "") {
                $l = $l -replace 'file\s*=\s*"[^"]*"', ('file="' + $RomImage + '"')
                if ($l -match 'flash_data\s*=') {
                    $l = $l -replace 'flash_data\s*=\s*"[^"]*"', ('flash_data="' + $FlashImage + '"')
                } elseif ($FlashImage -ne "") {
                    $l = $l.TrimEnd() + ', flash_data="' + $FlashImage + '"'
                }
            }
        }
        elseif ($l -match '^\s*com1\s*:') {
            $sawCom1 = $true
            if ($Com1Mode -eq 'pipe') {
                $l = 'com1: enabled=1, mode=pipe-server, dev="' + $Paths.pipe + '"'
            } else {
                $l = $l -replace 'dev\s*=\s*"[^"]*"', ('dev="' + $Paths.com1 + '"')
                if ($l -notmatch 'dev\s*=') { $l = 'com1: enabled=1, mode=file, dev="' + $Paths.com1 + '"' }
            }
        }
        elseif ($l -match '^\s*com2\s*:') {
            $sawCom2 = $true
            $l = $l -replace 'dev\s*=\s*"[^"]*"', ('dev="' + $Paths.com2 + '"')
            if ($l -notmatch 'dev\s*=') { $l = 'com2: enabled=1, mode=file, dev="' + $Paths.com2 + '"' }
        }
        elseif ($l -match '^\s*log\s*:') {
            $sawLog = $true
            $l = 'log: "' + $Paths.log + '"'
        }
        elseif ($l -match '^\s*ata\d+-master\s*:' -and $l -match 'type=disk') {
            if ($DiskImage -eq "") { throw "base config has a disk but no -Master image was given" }
            $sawDisk = $true
            $l = $l -replace 'path\s*=\s*"[^"]*"', ('path="' + $DiskImage + '"')
            if ($DiskMode -ne "") {
                $l = $l -replace 'mode\s*=\s*[A-Za-z0-9_-]+', ('mode=' + $DiskMode)
                if ($DiskMode -eq 'volatile' -or $DiskMode -eq 'undoable') {
                    if ($l -match 'journal\s*=') {
                        $l = $l -replace 'journal\s*=\s*"[^"]*"', ('journal="' + $Paths.journal + '"')
                    } else {
                        $l = $l.TrimEnd() + ', journal="' + $Paths.journal + '"'
                    }
                }
            }
        }
        elseif ($l -match '^\s*cpu\s*:') {
            $sawCpu = $true
            if ($CpuCount -gt 0 -and $l -match 'count\s*=\s*\d+') {
                $l = $l -replace 'count\s*=\s*\d+', ('count=' + $CpuCount)
            }
        }
        $out.Add($l)
    }

    # --- completeness: a missing com2/log line is silently no evidence -------
    if (-not $sawRom) { throw "base config has no romimage: line" }
    if (-not $sawCom1) { $out.Add('com1: enabled=1, mode=file, dev="' + $Paths.com1 + '"') }
    if (-not $sawCom2) { $out.Add('com2: enabled=1, mode=file, dev="' + $Paths.com2 + '"') }
    if (-not $sawLog)  { $out.Add('log: "' + $Paths.log + '"') }
    if ($DiskImage -ne "" -and -not $sawDisk) { throw "disk image requested but the base config has no ata*-master type=disk line" }
    if (-not $sawCpu -and $CpuCount -gt 0) { $out.Add("cpu: count=$CpuCount") }

    # --- hard safety check: no writable path may point into shared bochstest -
    # Read-only inputs (the master disk image and the private firmware copies)
    # are allowed explicitly; everything else must live under bochstest\par\.
    $allowed = @($DiskImage, $RomImage, $FlashImage) | Where-Object { $_ -ne "" }
    $bad = @()
    foreach ($l in $out) {
        if ($l -match '^\s*#') { continue }
        foreach ($m in [regex]::Matches($l, '=\s*"([^"]*)"')) {
            $p = $m.Groups[1].Value
            if ($p -notmatch '(?i)[\\/]bochstest[\\/]') { continue }
            $isPar = $p -match '(?i)[\\/]bochstest[\\/]par[\\/]'
            $isAllowed = ($allowed -contains $p)
            if (-not ($isPar -or $isAllowed)) { $bad += $l; break }
        }
        if ($l -match '^\s*log\s*:\s*"([^"]*)"') {
            $p = $Matches[1]
            if (($p -match '(?i)[\\/]bochstest[\\/]') -and ($p -notmatch '(?i)[\\/]bochstest[\\/]par[\\/]')) {
                $bad += $l
            }
        }
    }
    if ($bad.Count -gt 0) {
        throw ("config still points at shared bochstest files: " + ($bad -join "; "))
    }

    $text = ($out -join "`r`n") + "`r`n"
    Set-Content -Path $OutConfig -Value $text -NoNewline -Encoding ASCII
    return $OutConfig
}

# ---------------------------------------------------------------------------
# Guest-side evidence.  These are the numbers an A/B must compare once runs
# overlap: they come from the guest, not from the host clock.
# ---------------------------------------------------------------------------
function Get-ParGuestMetrics {
    param([string]$Com1 = "", [string]$Com2 = "", [string]$Log = "", [string]$Ring = "")
    $c1 = ""; $c2 = ""; $lx = ""; $rg = ""
    if ($Com1 -and (Test-Path $Com1)) { $c1 = Read-ParText $Com1 }
    if ($Com2 -and (Test-Path $Com2)) { $c2 = Read-ParText $Com2 }
    if ($Log  -and (Test-Path $Log))  { $lx = Read-ParText $Log }
    if ($Ring -and (Test-Path $Ring)) { $rg = Read-ParText $Ring }

    #
    # With PcdSse42HvDebugTransport=1 the driver's DEBUG output (KAT results,
    # exit counts, transport banner) goes to the memory ring, not COM2.  The
    # parser must read it from the ring capture, so the same metrics exist for
    # both transports and an A/B can compare them directly.
    #
    $hv = $c2 + "`n" + $rg

    function Cnt([string]$Hay, [string]$Needle) {
        if (-not $Hay -or -not $Needle) { return 0 }
        return [regex]::Matches($Hay, [regex]::Escape($Needle)).Count
    }
    function LastInt([string]$Hay, [string]$Pattern) {
        if (-not $Hay) { return $null }
        $ms = [regex]::Matches($Hay, $Pattern)
        if ($ms.Count -eq 0) { return $null }
        return [int]$ms[$ms.Count - 1].Groups[1].Value
    }

    $uptime = $null
    if ($c1) {
        $ms = [regex]::Matches($c1, '\[\s*(\d+\.\d{3,})\]\s')
        if ($ms.Count -gt 0) { $uptime = [double]$ms[$ms.Count - 1].Groups[1].Value }
    }
    $exits = $null
    if ($hv) {
        $ms = [regex]::Matches($hv, 'exits=(\d+)')
        if ($ms.Count -gt 0) {
            $vals = @($ms | ForEach-Object { [int]$_.Groups[1].Value })
            $exits = ($vals | Measure-Object -Maximum).Maximum
        }
    }
    $katPass = $null; $katFail = $null
    if ($hv) {
        $ms = [regex]::Matches($hv, 'KAT\]\s*=== Summary:\s*(\d+) passed,\s*(\d+) failed')
        if ($ms.Count -gt 0) {
            $last = $ms[$ms.Count - 1]
            $katPass = [int]$last.Groups[1].Value
            $katFail = [int]$last.Groups[2].Value
        }
    }

    return [ordered]@{
        com1_sha256     = Get-ParSha256 $Com1
        com2_sha256     = Get-ParSha256 $Com2
        ring_sha256     = Get-ParSha256 $Ring
        com1_bytes      = if ($Com1 -and (Test-Path $Com1)) { (Get-Item $Com1).Length } else { 0 }
        com2_bytes      = if ($Com2 -and (Test-Path $Com2)) { (Get-Item $Com2).Length } else { 0 }
        ring_bytes      = if ($Ring -and (Test-Path $Ring)) { (Get-Item $Ring).Length } else { 0 }
        log_bytes       = if ($Log  -and (Test-Path $Log))  { (Get-Item $Log).Length }  else { 0 }
        # ring-transport health: a gap must be visible, never silent
        ring_marker_lines = Cnt $rg "[bx ring:"
        ring_drop_lines = Cnt $rg "[bx ring: DROPPED"
        ring_skip_lines = Cnt $rg "[bx ring: skipped"
        ring_bad_lines  = Cnt $rg "[bx ring: bad record" + (Cnt $rg "[bx ring: unresynchronisable") + (Cnt $rg "[bx ring: corrupt WRAP")
        ring_resync     = Cnt $rg "[bx ring: consumer cursor"
        ring_rearm      = Cnt $rg "[bx ring: guest re-armed"
        ring_moved      = Cnt $rg "[bx ring: guest moved"
        ring_active     = $(if ($rg -match 'debug transport: ring') { 1 } else { 0 })
        ring_fallback   = $(if ($rg -match 'debug transport: serial') { 1 } else { 0 })
        # guest progress markers (A/B-safe)
        guest_uptime_s  = $uptime
        exit_count      = $exits
        kat_pass        = $katPass
        kat_fail        = $katFail
        kat_pass_lines  = Cnt $hv "KAT] PASS"
        kat_fail_lines  = Cnt $hv "KAT] FAIL"
        cpus_detected   = LastInt $c2 'detected\s+(\d+)\s+logical CPU'
        smp_brought_up  = Cnt $c1 "smp: Brought up"
        run_init        = Cnt $c1 "Run /init"
        kernel_panic    = Cnt $c1 "Kernel panic"
        selftest_entry  = Cnt $c1 "[SELFTEST] entry"
        s3init_entry    = Cnt $c1 "S3INIT: entry"
        s3init_writing  = Cnt $c1 "S3INIT: writing"
        s3init_wake_ok  = Cnt $c1 "S3INIT: WAKE-OK"
        s3init_fail     = Cnt $c1 "S3INIT: FAIL"
        # hypervisor-side health markers
        vm_entry_fail   = Cnt $hv "VM-entry failure:"
        triple_fault    = Cnt $hv "GUEST TRIPLE FAULT"
        gpr_bracket     = Cnt $hv "GPR-BRACKET"
        gate_flood      = Cnt $lx "gate descriptor is not valid"
        resets          = Cnt $lx "resetting"
        check_cr0       = Cnt $lx "check_CR0"
        # proof that the volatile overlay really engaged (from the bochs log)
        volatile_opened = $(if ($lx -match "volatile' disk opened") { 1 } else { 0 })
        volatile_line   = $(if ($lx -match "volatile' disk opened: ro-file is '[^']*', redolog is '[^']*'") { $Matches[0] } else { "" })
    }
}

# Copy every piece of evidence into symbols\kd\<tag>\ and never leave it only in
# bochstest\.  Returns the list of files copied.
function Copy-ParEvidence {
    param(
        [Parameter(Mandatory = $true)][string]$Tag,
        [Parameter(Mandatory = $true)]$Paths,
        [string[]]$Extra = @()
    )
    $art = $Paths.art
    New-Item -ItemType Directory -Force -Path $art | Out-Null
    $toCopy = @($Paths.cfg, $Paths.log, $Paths.com1, $Paths.com2, $Paths.vgaTxt,
                $Paths.key, $Paths.dbgLog, $Paths.rcFile, $Paths.runLog, $Paths.metaTxt)
    $toCopy += $Extra
    $copied = @()
    foreach ($f in $toCopy) {
        if ($f -and (Test-Path $f)) {
            $dst = Join-Path $art (Split-Path $f -Leaf)
            Copy-Item $f $dst -Force
            $copied += $dst
        }
    }
    return $copied
}

function Write-ParManifest {
    param([string]$Dir, [string]$OutFile = "")
    if (-not $OutFile) { $OutFile = Join-Path $Dir "MANIFEST.txt" }
    $rows = @("name,bytes,sha256,utc")
    foreach ($f in @(Get-ChildItem $Dir -File -Recurse | Where-Object { $_.Name -ne "MANIFEST.txt" })) {
        $rows += ("{0},{1},{2},{3}" -f $f.FullName.Substring($Dir.Length + 1), $f.Length,
                  (Get-ParSha256 $f.FullName), $f.LastWriteTimeUtc.ToString("o"))
    }
    $rows | Set-Content $OutFile -Encoding ASCII
    return $OutFile
}

function Get-ParFreeGB {
    $d = Get-PSDrive C
    return [Math]::Round($d.Free / 1GB, 2)
}

# Start-Process -PassThru cannot report the exit code once output is redirected
# (Windows PowerShell 5.1 closes the process handle), so the instance records
# its own exit code where the launcher can read it.  A missing record means the
# runner died before it could finish, which the launcher reports as a failure.
function Write-ParExitRecord {
    param([string]$PoolId, [string]$Tag, [int]$Code, [string]$Reason = "")
    if (-not $PoolId) { return }
    $d = Join-Path $script:ParPool $PoolId
    New-Item -ItemType Directory -Force -Path $d | Out-Null
    @(
        "tag    = $Tag",
        "code   = $Code",
        "reason = $Reason",
        "utc    = $((Get-Date).ToString('o'))",
        "pid    = $PID"
    ) | Set-Content (Join-Path $d "$Tag.exit.txt") -Encoding ASCII
}

# Bochs instances started by this package are identifiable: their config lives
# under bochstest\par\.  Anything else is foreign and must not be raced.
function Get-ParForeignBochsProcesses {
    $out = @()
    $parFull = [IO.Path]::GetFullPath($script:ParDir)
    foreach ($p in @(Get-ParBochsProcesses)) {
        $cfg = Get-ParBochsConfig $p
        $mine = $false
        if ($cfg) {
            try { $mine = [IO.Path]::GetFullPath($cfg).StartsWith($parFull, [StringComparison]::OrdinalIgnoreCase) } catch { $mine = $false }
        }
        if (-not $mine) { $out += [pscustomobject]@{ ProcessId = $p.ProcessId; Config = $cfg; CommandLine = $p.CommandLine } }
    }
    return @($out)
}
