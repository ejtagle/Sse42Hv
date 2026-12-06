# launch_par.ps1 -- bounded worker pool for N concurrent Bochs rig instances.
#
# Every instance runs bochstest\par\run_par.ps1 in its own process with its own
# tag, so every file, log, COM capture, KD pipe and VGA frame file is distinct.
# The pool is BOUNDED (default 2, max 3 on an 8-core host): Bochs is CPU-bound
# and single-threaded per guest CPU, so 2 instances x 2 vCPUs already use ~4
# cores.  The per-run wall clock is recorded, not assumed equal to a serial run.
#
# Preflight (all before the first instance starts):
#   * no compiler/build process is running              -> refuses
#   * no bochs (foreign or ours) is running             -> refuses
#   * no duplicate tags / no tag with existing evidence -> refuses
#   * no base disk image used exclusively by another job -> refuses
#     or by a foreign/writable bochs
#   * enough free disk space for the journals
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File bochstest\par\launch_par.ps1 `
#       -SpecFile bochstest\par\specs\same_rig_x3.json -MaxWorkers 3
#
# Spec: a JSON array of objects.  Keys are run_par.ps1 parameters in camelCase:
#   mode, tag, seconds, baseConfig, master, lb, efi, diskMode, stopMarker,
#   suspendWindow, stallSeconds, kd, noKdClient, frames, geom, cpuCount,
#   maxLogMB, maxComMB, maxFrames, frameEvery, kdClientSeconds,
#   bochs (path to the BX_LOG_RING bochs.exe), ringAddr (0x...), ringSize
param(
  [string]$SpecFile = "",
  [string]$Spec = "",
  [int]$MaxWorkers = 2,
  [string]$PoolTag = "",
  [switch]$DryRun,
  [switch]$Force,
  [switch]$AllowBuild,
  [switch]$AllowForeignBochs
)
$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "par_common.ps1")
Initialize-ParDirs

if ($MaxWorkers -lt 1 -or $MaxWorkers -gt 3) {
    throw "-MaxWorkers must be 1..3 on this 8-core host (2 is the safe default, 3 is the ceiling)"
}
if ($SpecFile -eq "" -and $Spec -eq "") { throw "give -SpecFile <json> or -Spec '<json>'" }
if ($SpecFile -ne "" -and $Spec -ne "") { throw "give only one of -SpecFile / -Spec" }

$rawSpec = if ($SpecFile -ne "") {
    if (-not (Test-Path $SpecFile)) { throw "spec file not found: $SpecFile" }
    Get-Content $SpecFile -Raw
} else { $Spec }

$parsed = ConvertFrom-Json $rawSpec
$jobsIn = @($parsed)
if ($jobsIn.Count -eq 1 -and $jobsIn[0] -is [array]) { $jobsIn = @($jobsIn[0]) }
if ($jobsIn.Count -eq 0) { throw "the spec has no jobs" }

# ---------------------------------------------------------------------------
# Normalise + validate every job BEFORE anything runs.
# ---------------------------------------------------------------------------
$validModes = @("Ovmf", "Clover", "WinPE")
$jobs = @()
$seenTags = @{}
foreach ($j in $jobsIn) {
    $o = [ordered]@{}
    $mode = [string]$j.mode
    if ($validModes -notcontains $mode) { throw "job mode '$mode' is not one of $($validModes -join '/')" }
    $tag = [string]$j.tag
    try { Assert-ParTag $tag } catch { throw "job tag invalid: $($_.Exception.Message)" }
    if ($seenTags.ContainsKey($tag)) { throw "duplicate tag '$tag' in the spec: tags must be unique" }
    $seenTags[$tag] = $true

    $seconds = if ($j.seconds) { [int]$j.seconds } else { 300 }
    if ($seconds -lt 5 -or $seconds -gt 3600) { throw "job $tag seconds=$seconds out of range (5..3600)" }
    $o.mode = $mode; $o.tag = $tag; $o.seconds = $seconds
    foreach ($k in @("baseConfig", "master", "lb", "efi", "diskMode", "stopMarker", "geom",
                     "bochs", "ringAddr")) {
        $v = [string]$j.$k
        if ($v -ne "") { $o[$k] = $v }
    }
    foreach ($k in @("suspendWindow", "stallSeconds", "cpuCount", "maxLogMB", "maxComMB",
                     "maxFrames", "frameEvery", "kdClientSeconds", "kdLate", "ringSize")) {
        if ($null -ne $j.$k) { $o[$k] = [int]$j.$k }
    }
    foreach ($k in @("kd", "noKdClient", "frames", "ring")) {
        if ($null -ne $j.$k) { $o[$k] = [bool]$j.$k }
    }
    $jobs += [pscustomobject]$o
}

# image exclusivity: volatile readers may share a base, writable users may not.
# diskMode "auto" means "the mode's default", which is volatile for both disk
# rigs, so it is treated as shared here; run_par.ps1 decides for real.
$masterUse = @{}
foreach ($j in $jobs) {
    $m = if ($j.PSObject.Properties.Name -contains "master") { $j.master } else { "" }
    if ($m -eq "") { continue }
    $dm = if ($j.PSObject.Properties.Name -contains "diskMode") { $j.diskMode } else { "auto" }
    if (-not $masterUse.ContainsKey($m)) {
        $masterUse[$m] = New-Object System.Collections.Generic.List[object]
    }
    $masterUse[$m].Add([pscustomobject]@{ tag = $j.tag; diskMode = $dm })
}
foreach ($m in $masterUse.Keys) {
    $uses = $masterUse[$m]                      # List[object]; @() on a List trips PS 5.1
    $writable = @($uses | Where-Object {
        $_.diskMode -ne "volatile" -and $_.diskMode -ne "undoable" -and $_.diskMode -ne "auto"
    })
    if ($writable.Count -gt 0 -and $uses.Count -gt 1) {
        $tags = @($uses | ForEach-Object { $_.tag }) -join ','
        throw ("image '$m' would be used by $($uses.Count) instances ($tags) " +
               "but $($writable[0].tag) asks for a writable mode ($($writable[0].diskMode))")
    }
}

# tag collisions: a tag with evidence already on disk is reused only with -Force
foreach ($j in $jobs) {
    $p = Get-ParPaths $j.tag
    if ((Test-Path $p.tagClaim) -and -not $Force) {
        throw "tag '$($j.tag)' is claimed ($($p.tagClaim)); wait for it or pass -Force"
    }
    if ((Test-Path $p.result) -and -not $Force) {
        throw "tag '$($j.tag)' already has evidence at $($p.art); choose a new tag or pass -Force"
    }
}

# build / bochs gates
if (-not $AllowBuild) { Assert-ParNoBuild }
if (-not $AllowForeignBochs) {
    $running = @(Get-ParBochsProcesses)
    if ($running.Count -gt 0) {
        $d = ($running | ForEach-Object { "pid=$($_.ProcessId) cfg=$(Get-ParBochsConfig $_)" }) -join "; "
        throw "refusing to start a pool: bochs already running ($($running.Count)): $d"
    }
}

# disk space and image busy checks
$freeGB = Get-ParFreeGB
if ($freeGB -lt 3.0) { throw "not enough free disk space: $freeGB GB (need >= 3 GB for the journals)" }
foreach ($m in $masterUse.Keys) {
    $mp = Join-Path $script:ParBoch $m
    if (-not (Test-Path $mp)) { throw "master image not found: $mp" }
    $dm = if ($masterUse[$m][0].diskMode -eq "auto") { "volatile" } else { $masterUse[$m][0].diskMode }
    $reasons = @(Test-ParImageBusy -ImagePath $mp -Mode $dm)
    if ($reasons.Count -gt 0) { throw ("image busy: " + ($reasons -join " | ")) }
}

# ---------------------------------------------------------------------------
# Pool bookkeeping
# ---------------------------------------------------------------------------
if ($PoolTag -eq "") { $PoolTag = "pool_" + (Get-Date -Format "yyyyMMdd_HHmmss") }
$poolRunDir = Join-Path $script:ParPool $PoolTag
$poolArtDir = Join-Path $script:ParArtRoot $PoolTag
New-Item -ItemType Directory -Force -Path $poolRunDir, $poolArtDir | Out-Null
$planPath = Join-Path $poolRunDir "POOL_SPEC.json"
$jobs | ConvertTo-Json -Depth 6 | Set-Content $planPath -Encoding ASCII
Copy-Item $planPath (Join-Path $poolArtDir "POOL_SPEC.json") -Force

$hostCpus = [Environment]::ProcessorCount   # WMI-free: CIM can block under VM teardown
$totalVcpus = 0
foreach ($j in $jobs) {
    $cfgName = if ($j.PSObject.Properties.Name -contains "baseConfig") { $j.baseConfig } else {
        switch ($j.mode) { "Ovmf" { "bc_master_ovmf.txt" } "Clover" { "bc_master_s3.txt" } "WinPE" { "bc_w_kdpipe.txt" } }
    }
    $c = Join-Path $script:ParBoch $cfgName
    if (Test-Path $c) {
        $txt = Get-Content $c -Raw
        if ($txt -match '(?m)^\s*cpu\s*:.*count\s*=\s*(\d+)') { $totalVcpus += [int]$Matches[1] } else { $totalVcpus += 1 }
    }
}

Write-Host "=== parallel rig pool $PoolTag ==="
Write-Host ("jobs          : {0}" -f $jobs.Count)
Write-Host ("max workers   : {0}   (host logical CPUs: {1}, sum of guest vCPUs: {2})" -f $MaxWorkers, $hostCpus, $totalVcpus)
Write-Host ("free disk     : {0} GB" -f $freeGB)
Write-Host "--- plan ---"
foreach ($j in $jobs) {
    $extra = @()
    foreach ($k in @("baseConfig", "master", "lb", "diskMode", "stopMarker")) {
        if ($j.PSObject.Properties.Name -contains $k) { $extra += "$k=$($j.$k)" }
    }
    if ($j.PSObject.Properties.Name -contains "kd" -and $j.kd) { $extra += "kd=on" }
    if ($j.PSObject.Properties.Name -contains "frames" -and $j.frames) { $extra += "frames=on" }
    if ($j.PSObject.Properties.Name -contains "ring" -and $j.ring) { $extra += "ring=on" }
    Write-Host ("  {0,-28} mode={1,-6} seconds={2,-4} {3}" -f $j.tag, $j.mode, $j.seconds, ($extra -join " "))
}
Write-Host ("--- timing semantics ---")
Write-Host "wall_s per instance is a CONTENDED wall clock. Do NOT compare it across arms or with a serial run."
Write-Host "Compare the guest's own progress: guest_uptime_s, exit_count, KAT counts, stop markers."
Write-Host ""

if ($DryRun) { Write-Host "dry run: nothing started"; exit 0 }

# ---------------------------------------------------------------------------
# Bounded pool
# ---------------------------------------------------------------------------
$runner = Join-Path $PSScriptRoot "run_par_probe.ps1"
$loadStart = $null
$poolSw = [Diagnostics.Stopwatch]::StartNew()
$queue = New-Object System.Collections.Queue
foreach ($j in $jobs) { $queue.Enqueue($j) }
$running = @()
$finished = @()
$scheduling = $true

function Quote-Arg([string]$s) {
    if ($s -eq "") { return '""' }
    if ($s -match '[\s"]') { return '"' + ($s -replace '"', '\"') + '"' }
    return $s
}
function Get-ParParamName([string]$k) { return $k.Substring(0, 1).ToUpper() + $k.Substring(1) }

while ($queue.Count -gt 0 -or $running.Count -gt 0) {
    while ($scheduling -and $running.Count -lt $MaxWorkers -and $queue.Count -gt 0) {
        # never start an instance during a build or next to a foreign bochs
        try {
            if (-not $AllowBuild) { Assert-ParNoBuild }
            if (-not $AllowForeignBochs) {
                $f = @(Get-ParForeignBochsProcesses)
                if ($f.Count -gt 0) { throw "foreign bochs pid=$($f[0].ProcessId) appeared" }
            }
        } catch {
            Write-Host ("!! not starting further instances: {0}" -f $_.Exception.Message)
            $scheduling = $false
            break
        }
        $j = $queue.Dequeue()
        $slot = $running.Count + $finished.Count + 1
        $la = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", $runner,
                "-Mode", $j.mode, "-Tag", $j.tag, "-Seconds", "$($j.seconds)",
                "-PoolId", $PoolTag, "-Slot", "$slot")
        foreach ($k in @("baseConfig", "master", "lb", "efi", "diskMode", "stopMarker", "geom",
                         "bochs", "ringAddr")) {
            if ($j.PSObject.Properties.Name -contains $k) { $la += @(("-" + (Get-ParParamName $k)), $j.$k) }
        }
        foreach ($k in @("suspendWindow", "stallSeconds", "cpuCount", "maxLogMB", "maxComMB",
                         "maxFrames", "frameEvery", "kdClientSeconds", "kdLate", "ringSize")) {
            if ($j.PSObject.Properties.Name -contains $k) {
                $la += @(("-" + (Get-ParParamName $k)), "$($j.$k)")
            }
        }
        if ($j.PSObject.Properties.Name -contains "kd" -and $j.kd) { $la += "-Kd" }
        if ($j.PSObject.Properties.Name -contains "noKdClient" -and $j.noKdClient) { $la += "-NoKdClient" }
        if ($j.PSObject.Properties.Name -contains "frames" -and $j.frames) { $la += "-Frames" }
        if ($j.PSObject.Properties.Name -contains "ring" -and $j.ring) { $la += "-Ring" }
        $argStr = ($la | ForEach-Object { Quote-Arg $_ }) -join " "

        $outLog = Join-Path $poolRunDir ("{0}.out.txt" -f $j.tag)
        $errLog = Join-Path $poolRunDir ("{0}.err.txt" -f $j.tag)
        $startedUtc = (Get-Date).ToString("o")
        $proc = Start-Process -FilePath "powershell.exe" -ArgumentList $argStr -PassThru `
                    -WindowStyle Hidden -RedirectStandardOutput $outLog -RedirectStandardError $errLog
        Write-Host ("[{0,6:N1}s] start {1,-28} pid={2} slot={3}" -f $poolSw.Elapsed.TotalSeconds, $j.tag, $proc.Id, $slot)
        $running += [pscustomobject]@{
            tag = $j.tag; job = $j; proc = $proc; slot = $slot
            startedUtc = $startedUtc; sw = [Diagnostics.Stopwatch]::StartNew()
            outLog = $outLog; errLog = $errLog
        }
    }

    Start-Sleep -Milliseconds 500
    $still = @()
    foreach ($r in $running) {
        if ($r.proc.HasExited) {
            $r.proc.WaitForExit(5000) | Out-Null
            $wall = [Math]::Round($r.sw.Elapsed.TotalSeconds, 1)
            # the runner records its own exit code (Start-Process cannot report
            # it when stdout/stderr are redirected in Windows PowerShell 5.1)
            $ecFile = Join-Path $poolRunDir ("{0}.exit.txt" -f $r.tag)
            $ec = $null; $exitReason = ""
            if (Test-Path $ecFile) {
                foreach ($ln in Get-Content $ecFile) {
                    if ($ln -match '^\s*code\s*=\s*(-?\d+)') { $ec = [int]$Matches[1] }
                    if ($ln -match '^\s*reason\s*=\s*(.*)$') { $exitReason = $Matches[1].Trim() }
                }
            }
            if ($null -eq $ec) {
                $ec = $r.proc.ExitCode
                if ($null -eq $ec) { $ec = -1; $exitReason = "no-exit-record" }
            }
            $res = Join-Path (Join-Path $script:ParArtRoot $r.tag) "RESULT.json"
            $g = $null
            if (Test-Path $res) { try { $g = Get-Content $res -Raw | ConvertFrom-Json } catch { $g = $null } }
            $finished += [pscustomobject]@{
                tag = $r.tag; mode = $r.job.mode; slot = $r.slot; exit = $ec
                exit_reason = $exitReason
                wall_s = $wall; startedUtc = $r.startedUtc; endedUtc = (Get-Date).ToString("o")
                runner_wall_s = $(if ($g) { $g.wall_s } else { $null })
                stop_reason = $(if ($g) { $g.stop_reason } else { "" })
                guest_uptime_s = $(if ($g) { $g.guest.guest_uptime_s } else { $null })
                exit_count = $(if ($g) { $g.guest.exit_count } else { $null })
                kat = $(if ($g) { "$($g.guest.kat_pass)/$($g.guest.kat_fail)" } else { "" })
                cpus_detected = $(if ($g) { $g.guest.cpus_detected } else { $null })
                run_init = $(if ($g) { $g.guest.run_init } else { $null })
                s3init_wake_ok = $(if ($g) { $g.guest.s3init_wake_ok } else { $null })
                contended = $(if ($g) { $g.contended } else { $null })
                frames = $(if ($g) { $g.frames.distinct } else { $null })
                kd_packets = $(if ($g) { $g.kd.packets } else { $null })
                kd_connected = $(if ($g) { $g.kd.connected_line } else { "" })
                evidence = $(if ($g) { $g.evidence_dir } else { "" })
                result_json = $res
            }
            Write-Host ("[{0,6:N1}s] done  {1,-28} exit={2} wall={3}s stop={4}" -f
                $poolSw.Elapsed.TotalSeconds, $r.tag, $ec, $wall, $finished[-1].stop_reason)
        } else {
            $still += $r
        }
    }
    $running = $still
}

# Jobs that were never started (a build or a foreign rig appeared mid-pool)
# are reported, never silently dropped.
$notStarted = @()
while ($queue.Count -gt 0) {
    $j = $queue.Dequeue()
    $notStarted += $j.tag
    $finished += [pscustomobject]@{
        tag = $j.tag; mode = $j.mode; slot = 0; exit = -1
        exit_reason = "not-started"
        wall_s = 0; startedUtc = ""; endedUtc = (Get-Date).ToString("o")
        runner_wall_s = $null; stop_reason = "not-started"; guest_uptime_s = $null
        exit_count = $null; kat = ""; cpus_detected = $null; run_init = $null
        s3init_wake_ok = $null; contended = $null; frames = $null
        kd_packets = $null; kd_connected = ""; evidence = ""
        result_json = ""
    }
}

# ---------------------------------------------------------------------------
# Pool report
# ---------------------------------------------------------------------------
$poolWall = [Math]::Round($poolSw.Elapsed.TotalSeconds, 1)
$rows = @("tag,mode,slot,exit,wall_s,runner_wall_s,stop_reason,guest_uptime_s,exit_count,kat,cpus_detected,run_init,s3init_wake_ok,contended,frames,kd_packets,kd_connected")
foreach ($f in $finished) {
    $rows += ("{0},{1},{2},{3},{4},{5},{6},{7},{8},{9},{10},{11},{12},{13},{14},{15},{16}" -f
        $f.tag, $f.mode, $f.slot, $f.exit, $f.wall_s, $f.runner_wall_s, $f.stop_reason,
        $f.guest_uptime_s, $f.exit_count, $f.kat, $f.cpus_detected, $f.run_init,
        $f.s3init_wake_ok, $f.contended, $f.frames, $f.kd_packets, $f.kd_connected)
}
$rows | Set-Content (Join-Path $poolArtDir "POOL.csv") -Encoding ASCII
Copy-Item (Join-Path $poolArtDir "POOL.csv") (Join-Path $poolRunDir "POOL.csv") -Force -ErrorAction SilentlyContinue

$summary = [ordered]@{
    pool = $PoolTag; startedUtc = $finished[0].startedUtc; endedUtc = (Get-Date).ToString("o")
    pool_wall_s = $poolWall; max_workers = $MaxWorkers; host_logical_cpus = $hostCpus
    sum_guest_vcpus = $totalVcpus
    load_pct_start = $loadStart
    load_pct_end = $null
    free_gb_end = (Get-ParFreeGB)
    instances = @($finished)
    timing_note = @("Per-instance wall_s is a contended wall clock and is NOT comparable across " +
                    "arms or against a serial run. Use guest_uptime_s / exit_count / KAT counts.")
    all_completed = (@($finished | Where-Object { $_.exit -ne 0 }).Count -eq 0)
    not_started = @($notStarted)
}
$summary | ConvertTo-Json -Depth 8 | Set-Content (Join-Path $poolArtDir "POOL.json") -Encoding ASCII

$txt = @()
$txt += "pool           = $PoolTag"
$txt += "max_workers    = $MaxWorkers   host_cpus=$hostCpus guest_vcpus=$totalVcpus"
$txt += "pool_wall_s    = $poolWall"
$txt += "instances      = $($finished.Count)"
$txt += ""
$txt += ("{0,-26} {1,-6} {2,-4} {3,-4} {4,8} {5,8} {6,-22} {7,6} {8,8} {9,9} {10,9} {11,9} {12,8}" -f
         "tag", "mode", "slot", "exit", "wall_s", "guest_s", "stop", "kat", "cpus", "/init", "WAKE-OK", "exits", "kd_pkts")
foreach ($f in $finished) {
    $txt += ("{0,-26} {1,-6} {2,-4} {3,-4} {4,8} {5,8} {6,-22} {7,6} {8,8} {9,9} {10,9} {11,9} {12,8}" -f
        $f.tag, $f.mode, $f.slot, $f.exit, $f.wall_s, $f.guest_uptime_s, $f.stop_reason,
        $f.kat, $f.cpus_detected, $f.run_init, $f.s3init_wake_ok, $f.exit_count, $f.kd_packets)
}
$txt += ""
$txt += "TIMING: wall_s is CONTENDED (pool of $MaxWorkers on $hostCpus logical CPUs)."
$txt += "        Do NOT compare wall_s across arms or with a serial run."
$txt += "        A/B must use guest_uptime_s, exit_count and the KAT/marker counts."
$txt += "evidence: $poolArtDir"
$txt | Set-Content (Join-Path $poolArtDir "POOL.txt") -Encoding ASCII
Write-Host ""
$txt | ForEach-Object { Write-Host $_ }

$bad = @($finished | Where-Object { $_.exit -ne 0 })
if ($bad.Count -gt 0) {
    Write-Host ("!! {0} instance(s) did not complete: {1}" -f $bad.Count, (($bad | ForEach-Object { $_.tag }) -join ", "))
    exit 1
}
exit 0
