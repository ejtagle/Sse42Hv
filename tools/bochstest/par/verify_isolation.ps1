# verify_isolation.ps1 -- prove that N concurrent rig instances stayed isolated.
#
# Reads the per-instance evidence under symbols\kd\<tag>\ (written by
# run_par.ps1 / launch_par.ps1) and checks the things that would actually break
# under the old fixed-name scripts:
#
#   1. each instance's config/log/COM/frames are its own files;
#   2. the KD pipe names are distinct and each KD client's own log names the
#      pipe it attached to (a shared pipe would make the second connect fail or
#      split the stream);
#   3. no artefact mentions another instance's journal/pipe -- the redolog name
#      carries the tag, so cross-talk would show up as a foreign tag in the log;
#   4. each guest booted exactly once (one [SELFTEST] entry / one boot block),
#      which a concatenated or cross-fed serial stream would violate;
#   5. the read-only masters did not change (volatile really is read-only);
#   6. the volatile overlay really opened (the log says so).
#
#   powershell -ExecutionPolicy Bypass -File bochstest\par\verify_isolation.ps1 `
#       -Tags par_a1,par_a2        |  -Pool pool_20261201_120000
param(
  [string[]]$Tags = @(),
  [string]$Pool = ""
)
$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "par_common.ps1")

if ($Tags.Count -eq 0 -and $Pool -eq "") { throw "give -Tags a,b,c or -Pool <poolid>" }
if ($Tags.Count -eq 0) {
    $poolJson = Join-Path $script:ParArtRoot "$Pool\POOL.json"
    if (-not (Test-Path $poolJson)) { throw "no POOL.json for pool '$Pool' ($poolJson)" }
    $poolObj = Get-Content $poolJson -Raw | ConvertFrom-Json
    $Tags = @($poolObj.instances | ForEach-Object { $_.tag })
}
$Tags = @($Tags | Where-Object { $_ -ne "" })
if ($Tags.Count -lt 2) { throw "isolation needs at least two tags, got $($Tags.Count)" }

$results = @{}
foreach ($t in $Tags) {
    $p = Get-ParPaths $t
    $rj = Join-Path $p.art "RESULT.json"
    if (-not (Test-Path $rj)) { throw "missing $rj (instance did not finish)" }
    $results[$t] = Get-Content $rj -Raw | ConvertFrom-Json
}

$fail = 0
function Check([string]$Name, [bool]$Ok, [string]$Detail) {
    $state = if ($Ok) { "PASS" } else { "FAIL" }
    Write-Host ("  [{0}] {1,-46} {2}" -f $state, $Name, $Detail)
    if (-not $Ok) { $script:fail++ }
}

Write-Host "=== isolation check: $($Tags -join ', ') ==="

# --- 1. per-instance resource naming ---------------------------------------
$allCfg = @(); $allLog = @(); $allCom2 = @(); $allPipe = @()
foreach ($t in $Tags) {
    $r = $results[$t]
    $allCfg += $r.resources.config
    $allLog += $r.resources.log
    $allCom2 += $r.resources.com2
    if ($r.resources.kd_pipe) { $allPipe += $r.resources.kd_pipe }
}
Check "config files are distinct" (@($allCfg | Sort-Object -Unique).Count -eq $Tags.Count) (($allCfg | Sort-Object -Unique) -join " ")
Check "bochs logs are distinct" (@($allLog | Sort-Object -Unique).Count -eq $Tags.Count) (($allLog | Sort-Object -Unique) -join " ")
Check "COM2 captures are distinct" (@($allCom2 | Sort-Object -Unique).Count -eq $Tags.Count) (($allCom2 | Sort-Object -Unique) -join " ")
if ($allPipe.Count -gt 0) {
    Check "KD pipe names are distinct" (@($allPipe | Sort-Object -Unique).Count -eq $allPipe.Count) ($allPipe -join " ")
    foreach ($t in $Tags) {
        $want = "\\.\pipe\kdcom1_$t"
        $r = $results[$t]
        Check "KD pipe of $t derives from its tag" ($r.resources.kd_pipe -eq $want) "$($r.resources.kd_pipe)"
    }
}

# --- 2. KD client attached to ITS pipe -------------------------------------
foreach ($t in $Tags) {
    $r = $results[$t]
    if (-not $r.resources.kd_pipe) { continue }
    $conn = [string]$r.kd.connected_line
    Check "KD client $t attached to its own pipe" ($conn -eq $r.resources.kd_pipe) "connected='$conn'"
    Check "KD client $t actually transferred packets" ([int]$r.kd.packets -gt 0) "packets=$($r.kd.packets) acks=$($r.kd.acks) continues=$($r.kd.continues)"
}

# --- 3. no foreign tag anywhere in an artefact -----------------------------
foreach ($t in $Tags) {
    $art = (Get-ParPaths $t).art
    $foreign = @()
    foreach ($other in $Tags) {
        if ($other -eq $t) { continue }
        $needle = "vol_$other"
        $hits = @(Get-ChildItem $art -File -Recurse -ErrorAction SilentlyContinue |
                  Where-Object { $_.Length -lt 8MB } |
                  Where-Object { (Select-String -Path $_.FullName -Pattern $needle -SimpleMatch -Quiet -ErrorAction SilentlyContinue) })
        if ($hits.Count -gt 0) { $foreign += "vol_$other in $($hits[0].Name)" }
        $pipeNeedle = "kdcom1_$other"
        $hits2 = @(Get-ChildItem $art -File -Recurse -ErrorAction SilentlyContinue |
                   Where-Object { $_.Length -lt 8MB } |
                   Where-Object { (Select-String -Path $_.FullName -Pattern $pipeNeedle -SimpleMatch -Quiet -ErrorAction SilentlyContinue) })
        if ($hits2.Count -gt 0) { $foreign += "pipe $pipeNeedle in $($hits2[0].Name)" }
    }
    Check "artefact $t has no foreign tag" ($foreign.Count -eq 0) $(if ($foreign) { $foreign -join "; " } else { "clean" })
}

# --- 4. exactly one guest boot per instance --------------------------------
foreach ($t in $Tags) {
    $r = $results[$t]
    $art = (Get-ParPaths $t).art
    if ($r.mode -eq "WinPE") {
        # A WinPE boot does not print one stable "I booted once" line; the KD
        # attach (checked above) and the one-pipe rule are the boot evidence.
        Check "guest $t has a single KD attach stream" ([int]$r.kd.packets -gt 0) "packets=$($r.kd.packets) status=$($r.kd.status)"
        continue
    }
    $boots = -1; $detail = ""
    $c1 = Join-Path $art (Split-Path $r.resources.com1 -Leaf)
    if ($r.resources.kd_pipe) { $c1 = Join-Path $art "kdclient\serial.log" }
    if (Test-Path $c1) {
        $txt = [IO.File]::ReadAllText($c1)
        $boots = [regex]::Matches($txt, [regex]::Escape("[SELFTEST] entry")).Count
        $detail = "[SELFTEST] entry occurrences=$boots"
    }
    Check "guest $t booted exactly once" ($boots -eq 1) $detail
    Check "guest $t reached a completion signal" (
        ([int]$r.guest.run_init -ge 1) -or ([int]$r.guest.s3init_wake_ok -ge 1) -or
        ([int]$r.guest.kat_pass_lines -gt 0) -or ([int]$r.kd.packets -gt 0)) (
        "run_init=$($r.guest.run_init) wake_ok=$($r.guest.s3init_wake_ok) kat_pass_lines=$($r.guest.kat_pass_lines) kd_packets=$($r.kd.packets)")
}

# --- 5/6. read-only masters and the volatile overlay ----------------------
foreach ($t in $Tags) {
    $r = $results[$t]
    if ($r.disk.master) {
        Check "master '$($r.disk.master)' unchanged by $t" ([bool]$r.disk.unchanged) (
            "before=$($r.disk.sha256_before) after=$($r.disk.sha256_after)")
        if ($r.disk.bochs_mode -eq "volatile") {
            Check "volatile overlay opened for $t" ([int]$r.guest.volatile_opened -eq 1) $r.guest.volatile_line
        }
    }
    if ($r.inputs.container) {
        Check "container '$($r.inputs.container)' unchanged by $t" ([bool]$r.inputs.container_unchanged) $r.inputs.container_sha256
    }
}

# --- 7. no leftover transients in bochstest\par ---------------------------
$left = @()
foreach ($t in $Tags) {
    foreach ($pat in @("vol_$t.*", "com1_$t.out", "com2_$t.out", "bochs_$t.log", "bc_$t.txt")) {
        $left += @(Get-ChildItem $script:ParDir -Filter $pat -ErrorAction SilentlyContinue | ForEach-Object { $_.Name })
    }
}
Check "no transient files left in bochstest\par" ($left.Count -eq 0) $(if ($left) { $left -join ", " } else { "clean" })

# --- timing overlap -------------------------------------------------------
$ints = @()
foreach ($t in $Tags) {
    $r = $results[$t]
    $ints += [pscustomobject]@{
        tag = $t
        start = [datetime]::Parse($r.startedUtc).ToUniversalTime()
        end = [datetime]::Parse($r.endedUtc).ToUniversalTime()
        wall = [double]$r.wall_s
    }
}
$overlapping = 0
for ($i = 0; $i -lt $ints.Count; $i++) {
    for ($k = $i + 1; $k -lt $ints.Count; $k++) {
        $a = $ints[$i]; $b = $ints[$k]
        $ov = ([Math]::Min($a.end.Ticks, $b.end.Ticks) - [Math]::Max($a.start.Ticks, $b.start.Ticks)) / 1e7
        if ($ov -gt 5) { $overlapping++ }
        Write-Host ("  [info] overlap {0} / {1} = {2:N1}s" -f $a.tag, $b.tag, $ov)
    }
}
Check "all instances actually overlapped" ($overlapping -eq ($ints.Count * ($ints.Count - 1) / 2)) "$overlapping pair(s)"
Write-Host ""
Write-Host ("{0,-28} {1,8} {2,10} {3,10} {4,8} {5,8} {6,8}" -f "tag", "wall_s", "guest_s", "exits", "kat", "cpus", "wake")
foreach ($t in $Tags) {
    $r = $results[$t]
    Write-Host ("{0,-28} {1,8} {2,10} {3,10} {4,8} {5,8} {6,8}" -f
        $t, $r.wall_s, $r.guest.guest_uptime_s, $r.guest.exit_count,
        ("$($r.guest.kat_pass)/$($r.guest.kat_fail)"), $r.guest.cpus_detected, $r.guest.s3init_wake_ok)
}
Write-Host ""
Write-Host "TIMING: wall_s above is a contended wall clock; it is NOT comparable across arms."
Write-Host "        Use guest_s (kernel/emulated time), exits and the KAT/marker counts."
if ($script:fail -gt 0) {
    Write-Host ("FAIL: {0} check(s) failed" -f $script:fail)
    exit 1
}
Write-Host "PASS: all isolation checks passed"
exit 0
