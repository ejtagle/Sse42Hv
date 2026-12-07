# CI rig assertion (see docs/CI.md).
#
# Reads the two serial captures and the Bochs log and decides whether the
# emulated boot did what the workflow claims.  It is deliberately strict about
# markers and deliberately *not* strict about a hard-coded KAT total: the
# total is read from the run and checked against the number of KAT_PASS sites
# in the source, so adding a KAT does not require editing this file.
#
#   powershell -File .github\scripts\assert-rig.ps1 `
#       -Com1 out\ci-rig\com1.out -Com2 out\ci-rig\com2.out `
#       -BochsLog out\ci-rig\bochs.log -KatAudit out\ci-rig\kat-audit.txt

param(
    [Parameter(Mandatory = $true)][string]$Com1,
    [Parameter(Mandatory = $true)][string]$Com2,
    [Parameter(Mandatory = $true)][string]$BochsLog,
    [string]$KatAudit = ""
)

$ErrorActionPreference = "Stop"

$errors = New-Object System.Collections.Generic.List[string]

function Read-Text([string]$Path) {
    # .NET APIs, not Test-Path/Get-Content: the latter go through the
    # PowerShell FileSystem provider, which a restricted runner token can
    # sometimes stat-fail even when the file is readable.  The capture files
    # are inputs, not optional.
    if ([System.IO.File]::Exists($Path)) { return [System.IO.File]::ReadAllText($Path) }
    return ""
}

function Need([string]$What, [string]$Text, [string]$Pattern) {
    if ($Text -notmatch $Pattern) {
        $errors.Add("MISSING: $What  (pattern: $Pattern)")
    }
}

function Forbid([string]$What, [string]$Text, [string]$Pattern) {
    if ($Text -match $Pattern) {
        $errors.Add("FORBIDDEN: $What  (pattern: $Pattern)")
    }
}

$com1 = Read-Text $Com1
$com2 = Read-Text $Com2
$log  = Read-Text $BochsLog

# ---------------------------------------------------------------------------
# The KAT total.  The run prints "[KAT] === Summary: N passed, M failed ===".
# The static KAT_PASS site count is the floor: four tests are table-driven and
# add a PASS per row, so N is >= the site count (171 vs 167 at the time of
# writing).  This asserts both "the whole battery ran" and "nothing failed"
# without pinning a total that a new KAT would invalidate.
# ---------------------------------------------------------------------------
$katMatch = [regex]::Match($com2, '\[KAT\] === Summary: (\d+) passed, (\d+) failed ===')
$katTotal = 0
if (-not $katMatch.Success) {
    $errors.Add("MISSING: '[KAT] === Summary: <N> passed, 0 failed ===' in COM2 - the KAT battery did not complete (or reported failures)")
} else {
    $katTotal = [int]$katMatch.Groups[1].Value
    $katFailed = [int]$katMatch.Groups[2].Value
    if ($katFailed -ne 0) {
        $errors.Add("KAT FAILED: $katFailed failure(s) reported")
    }
    if ($katTotal -le 0) {
        $errors.Add("KAT total is zero")
    }
}

$floor = 0
if ($KatAudit -ne "" -and [System.IO.File]::Exists($KatAudit)) {
    $auditText = [System.IO.File]::ReadAllText($KatAudit)
    $m = [regex]::Match($auditText, 'KAT_PASS sites in file\s*:\s*(\d+)')
    if ($m.Success) { $floor = [int]$m.Groups[1].Value }
}
if ($floor -le 0) {
    Write-Output "WARNING: KAT floor not read from '$KatAudit'; using 1"
    $floor = 1
}
if ($katTotal -lt $floor) {
    $errors.Add("KAT SHORT: run reported $katTotal passes, but the source has $floor KAT_PASS call sites - part of the battery was skipped")
}

# ---------------------------------------------------------------------------
# The driver banner / entry path (all DEBUG_INFO on COM2).
# ---------------------------------------------------------------------------
Need "KAT harness begin"            $com2 '\[KAT\] === Emulator KAT harness begin ==='
Need "driver CPU detection line"    $com2 '\[Sse42Hv\] detected \d+ logical CPU\(s\)'
Need "driver VMX initialisation"    $com2 '\[Sse42Hv\] initialising VMX'
Need "deferred launch decision"     $com2 '\[Sse42Hv\] launching BSP guest \(VMLAUNCH, deferred\)'
Need "ExitBootServices bookkeeping" $com2 '\[Sse42Hv\] ExitBootServices: host state is in reserved memory'
#
# The verbose guest self-test runs in VMX non-root and is part of the claim:
# it is exactly the CPUID.0BH.1 check whose hard-coded EAX == 4 killed the
# boot on the single-vCPU rig.  A failing (or silently disabled) self-test
# must not pass this gate.
#
Need "verbose guest self-test"      $com2 '\[Sse42Hv\] === GUEST SELF-TEST PASSED'
Forbid "guest self-test failure"    $com2 'GUEST SELF-TEST FAILED'

$driverLines = ([regex]::Matches($com2, '(?m)^\[Sse42Hv\]')).Count
if ($driverLines -lt 10) {
    $errors.Add("driver log looks truncated: only $driverLines '[Sse42Hv]' lines")
}

# ---------------------------------------------------------------------------
# The launcher: ReadyToBoot hook, EBS handoff, and the post-VMLAUNCH guest
# workload.  The CPUID vendor values are the driver's own "Sse42HvDxe"
# signature; a failed VMLAUNCH would return the host CPU's values instead.
# ---------------------------------------------------------------------------
Need "launcher DXE entry"          $com1 'CI-LAUNCHER: DXE driver entry reached'
Need "launcher RTB armed"          $com1 'CI-LAUNCHER: ReadyToBoot notification armed'
Need "launcher RTB call"           $com1 'CI-LAUNCHER: ReadyToBoot - calling ExitBootServices'
Need "launcher EBS returned"       $com1 'CI-LAUNCHER: ExitBootServices returned'
Need "guest CPUID vendor leaf"     $com1 'guest CPUID\.40000000H eax=0x[0-9A-F]{16} ebx=0x0000000034657353 ecx=0x0000000044764832 edx=0x0000000000006578'
Need "guest workload finished"     $com1 'CI-LAUNCHER: guest workload done'

# ---------------------------------------------------------------------------
# Failure paths that must not appear (these are the markers the project's
# crash_detect / verify scripts treat as a failed boot).
# ---------------------------------------------------------------------------
Forbid "launch gate refusal"   $com2 'launch gate: (REFUSING|refusing)'
Forbid "BSP launch failure"    $com2 '\[Sse42Hv\] BSP launch failed'
Forbid "VmxInitialize failure" $com2 'VmxInitialize failed'
Forbid "copy-sync drift"       $com2 'COPY-SYNC: .*drifted'
Forbid "triple fault"          $com2 'GUEST TRIPLE FAULT|triple fault'
Forbid "VM-entry failure"      $com2 'VM-entry failure'
Forbid "FATAL-HALT"            $com2 'FATAL-HALT'
Forbid "bochs panic"           $log  '>>PANIC<<|BX_PANIC|triple fault|VM-entry failure'

Write-Output "KAT total reported   : $katTotal (floor from source: $floor)"
Write-Output "driver lines (COM2)  : $driverLines"
Write-Output "driver log bytes     : $($com2.Length)"
Write-Output "launcher log bytes   : $($com1.Length)"
Write-Output "bochs log bytes      : $($log.Length)"

if ($errors.Count -gt 0) {
    Write-Output ""
    Write-Output "RIG ASSERTION: FAILED"
    foreach ($e in $errors) { Write-Output "  $e" }
    exit 1
}

Write-Output ""
Write-Output "RIG ASSERTION: PASS - KAT $katTotal/0, driver entry path, deferred VMLAUNCH, guest CPUID under VMX, no crash markers"
exit 0
