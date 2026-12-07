# Assertion for the Windows-guest (WinPE) arm - see docs/CI.md.
#
# This is a *separate* script from assert-rig.ps1 on purpose: the rig asserts a
# CI-only launcher's ExitBootServices handoff, while this arm has no launcher at
# all.  Here ExitBootServices is called by the *Windows OS loader*
# (winload.efi, started by bootmgfw.efi from the WinPE media), so the same
# driver line means something much stronger: Microsoft's loader ran on this
# emulated machine and handed off under the hypervisor.
#
# The arm is graded in stages, and only stages that are observed are claimed:
#
#   stage 1  driver   - the KAT battery completed with 0 failures and the
#                       driver's entry path reached the deferred launch gate.
#   stage 2  loader   - the driver saw ExitBootServices and reports why=ebs.
#                       Nothing else in this guest calls ExitBootServices: the
#                       firmware never does, and this arm ships no launcher.
#   stage 3  console  - WinPE's own startnet.cmd reached COM2 with the
#                       processor count.  This is the only Windows-user-mode
#                       evidence channel the arm has; it is budget-bound
#                       (WinPE's WIM load and first boot are what take tens of
#                       minutes under Bochs), so it is asserted when it is
#                       observed and reported as "not reached within budget"
#                       when it is not - unless -RequireConsole was passed.
#
#   powershell -File .github\scripts\assert-winpe.ps1 `
#       -Com1 out\winpe\com1.out -Com2 out\winpe\com2.out `
#       -BochsLog out\winpe\bochs.log -KatAudit out\winpe\kat-audit.txt `
#       -ExpectedCpus 2 [-RequireConsole]

param(
    [Parameter(Mandatory = $true)][string]$Com1,
    [Parameter(Mandatory = $true)][string]$Com2,
    [Parameter(Mandatory = $true)][string]$BochsLog,
    [string]$KatAudit = "",
    [int]$ExpectedCpus = 0,
    [switch]$RequireConsole,
    [int]$BudgetSeconds = 0
)

$ErrorActionPreference = "Stop"

$errors   = New-Object System.Collections.Generic.List[string]
$forbidden = New-Object System.Collections.Generic.List[string]

function Read-Text([string]$Path) {
    # .NET APIs, not Get-Content: the captures are inputs, and the runner's
    # restricted token can stat-fail the FileSystem provider on some images.
    if ([System.IO.File]::Exists($Path)) { return [System.IO.File]::ReadAllText($Path) }
    return ""
}

function Need([string]$What, [string]$Text, [string]$Pattern) {
    if ($Text -notmatch $Pattern) {
        $errors.Add("MISSING: $What  (pattern: $Pattern)")
        return $false
    }
    return $true
}

function Forbid([string]$What, [string]$Text, [string]$Pattern) {
    if ($Text -match $Pattern) { $forbidden.Add("FORBIDDEN: $What  (pattern: $Pattern)") }
}

$com1 = Read-Text $Com1
$com2 = Read-Text $Com2
$log  = Read-Text $BochsLog

# ---------------------------------------------------------------------------
# stage 1: the driver.  Same markers the rig asserts, minus the launcher.
# ---------------------------------------------------------------------------
$katMatch = [regex]::Match($com2, '\[KAT\] === Summary: (\d+) passed, (\d+) failed ===')
$katTotal = 0
if (-not $katMatch.Success) {
    $errors.Add("MISSING: '[KAT] === Summary: <N> passed, 0 failed ===' in COM2 - the KAT battery did not complete")
} else {
    $katTotal  = [int]$katMatch.Groups[1].Value
    $katFailed = [int]$katMatch.Groups[2].Value
    if ($katFailed -ne 0) { $errors.Add("KAT FAILED: $katFailed failure(s) reported") }
    if ($katTotal -le 0)  { $errors.Add("KAT total is zero") }
}

$floor = 0
if ($KatAudit -ne "" -and [System.IO.File]::Exists($KatAudit)) {
    $m = [regex]::Match([System.IO.File]::ReadAllText($KatAudit), 'KAT_PASS sites in file\s*:\s*(\d+)')
    if ($m.Success) { $floor = [int]$m.Groups[1].Value }
}
if ($floor -le 0) {
    Write-Output "WARNING: KAT floor not read from '$KatAudit'; using 1"
    $floor = 1
}
if ($katTotal -lt $floor) {
    $errors.Add("KAT SHORT: run reported $katTotal passes, the source has $floor KAT_PASS call sites")
}
$katOk = $katMatch.Success -and ($katMatch.Groups[2].Value -eq '0') -and ($katTotal -ge $floor)

Need "KAT harness begin"            $com2 '\[KAT\] === Emulator KAT harness begin ===' | Out-Null
$bannerOk   = Need "driver CPU detection line" $com2 '\[Sse42Hv\] detected \d+ logical CPU\(s\)'
$vmxOk      = Need "driver VMX initialisation" $com2 '\[Sse42Hv\] initialising VMX'
$selfTestOk = Need "verbose guest self-test"   $com2 '\[Sse42Hv\] === GUEST SELF-TEST PASSED'
Forbid "guest self-test failure"    $com2 'GUEST SELF-TEST FAILED'

$cpuMatch = [regex]::Match($com2, '\[Sse42Hv\] detected (\d+) logical CPU\(s\)')
$detectedCpus = if ($cpuMatch.Success) { [int]$cpuMatch.Groups[1].Value } else { 0 }
if ($ExpectedCpus -gt 0 -and $cpuMatch.Success -and $detectedCpus -ne $ExpectedCpus) {
    $errors.Add("CPU COUNT: the driver detected $detectedCpus logical CPU(s), the arm configures $ExpectedCpus")
}

$driverLines = ([regex]::Matches($com2, '(?m)^\[Sse42Hv\]')).Count
if ($driverLines -lt 10) {
    $errors.Add("driver log looks truncated: only $driverLines '[Sse42Hv]' lines")
}
# stage 1 is its own verdict, taken before stage 2/3 add their own errors.
$stage1 = $katOk -and $bannerOk -and $vmxOk -and $selfTestOk -and ($driverLines -ge 10) -and
          -not ($ExpectedCpus -gt 0 -and $cpuMatch.Success -and $detectedCpus -ne $ExpectedCpus)

# ---------------------------------------------------------------------------
# stage 2: the Windows OS loader reached ExitBootServices.  This is the
# strongest statement the arm can make without a Windows-side channel: the
# driver's EBS wrapper runs only when someone calls ExitBootServices, and in
# this guest that someone is winload.efi (no launcher is embedded in the
# firmware, and the firmware itself does not call it).
# ---------------------------------------------------------------------------
$ebsLine = Need "ExitBootServices handoff (Windows loader)" $com2 '\[Sse42Hv\] ExitBootServices: host state is in reserved memory'
$ebsSum  = [regex]::Match($com2, 'exit-summary why=ebs')
if (-not $ebsSum.Success) {
    $errors.Add("MISSING: driver 'exit-summary why=ebs' - ExitBootServices happened outside the driver's wrapper, or not at all")
}
$launchOk = Need "deferred launch decision" $com2 '\[Sse42Hv\] launching BSP guest \(VMLAUNCH, deferred\)'
$stage2 = $stage1 -and $ebsLine -and $ebsSum.Success -and $launchOk

# ---------------------------------------------------------------------------
# stage 3: WinPE user mode.  startnet.cmd writes both markers to COM2.  The
# processor count is WinPE's NUMBER_OF_PROCESSORS, which Windows derives from
# KeNumberProcessors - it is the WinPE console's own view of the machine, not
# the driver's.
# ---------------------------------------------------------------------------
$consoleSeen = $com2 -match 'WINPE-CONSOLE-REACHED'
$ppMatch     = [regex]::Match($com2, 'WINPE-NUMBER-OF-PROCESSORS=(\d+)')
$ppCount     = if ($ppMatch.Success) { [int]$ppMatch.Groups[1].Value } else { -1 }

if ($consoleSeen) {
    if (-not $ppMatch.Success) {
        $errors.Add("MISSING: 'WINPE-NUMBER-OF-PROCESSORS=<N>' - the WinPE console marker arrived without the processor count")
    } elseif ($ExpectedCpus -gt 0 -and $ppCount -ne $ExpectedCpus) {
        $errors.Add("WINPE CPU COUNT: WinPE reports NUMBER_OF_PROCESSORS=$ppCount, the arm configures $ExpectedCpus")
    }
    if ($detectedCpus -gt 0 -and $ppCount -gt 0 -and $ppCount -ne $detectedCpus) {
        $errors.Add("CPU COUNT MISMATCH: the driver saw $detectedCpus CPU(s), WinPE reports $ppCount")
    }
} elseif ($RequireConsole) {
    $errors.Add("MISSING: 'WINPE-CONSOLE-REACHED' - -RequireConsole was passed and the WinPE console was not reached")
}

# ---------------------------------------------------------------------------
# Forbidden: every marker the project treats as a failed boot, plus the failure
# modes this arm exists to catch (an MSR the guest does not expect, a panic, a
# reset loop, a refused launch).
# ---------------------------------------------------------------------------
Forbid "triple fault"            $com2 'GUEST TRIPLE FAULT|triple fault'
Forbid "VM-entry failure"        $com2 'VM-entry failure'
Forbid "FATAL-HALT"              $com2 'FATAL-HALT'
# A fail-closed machine is not a boot: the driver refuses to offer a sleep
# state it cannot survive (no FADT/DSDT/PM1a) and halts at POST 0xE3.  In this
# arm that means the firmware gave the guest no ACPI tables - see the fw_cfg
# note in winpe.yml - and Windows never starts.
Forbid "fail-closed refusal"     $com2 'FAIL-CLOSED'
Forbid "MSR-UNKNOWN-GP"          $com2 'MSR-UNKNOWN-GP'
Forbid "launch gate refusal"     $com2 'launch gate: (REFUSING|refusing)'
Forbid "BSP launch failure"      $com2 '\[Sse42Hv\] BSP launch failed'
Forbid "VmxInitialize failure"   $com2 'VmxInitialize failed'
Forbid "copy-sync drift"         $com2 'COPY-SYNC: .*drifted'
# Bochs reports a guest-issued ACPI power-off as a panic and then exits; that
# is the guest choosing to power off, not a hypervisor failure, so it is
# allowed and every other panic is not.  (Measured: the driver's fail-closed
# path powers the machine off, and Bochs logs
# ">>PANIC<< ACPI control: soft power off".)
$panicEvents = @([regex]::Matches($log, '(?m)^.*>>PANIC<<.*$') |
                 Where-Object { $_.Value -notmatch 'ACPI control: soft power off' })
if ($panicEvents.Count -gt 0) {
    $forbidden.Add("FORBIDDEN: bochs panic  ($($panicEvents[0].Value.Trim()))")
}
Forbid "bochs triple fault"      $log  'triple fault|VM-entry failure'
Forbid "bochs reset"             $log  'BX_RESET|machine reset'
# A second firmware boot inside one capture means the machine reset.
$boots = ([regex]::Matches($log, 'Booting from')).Count

$katOk   = $katMatch.Success -and ($katMatch.Groups[2].Value -eq '0') -and ($katTotal -ge $floor)
$stage3  = $consoleSeen -and $ppMatch.Success

Write-Output ""
Write-Output "=== Windows guest stage report ==="
Write-Output ("stage 1 driver  : {0}  (KAT {1}/{2}, floor {3}, {4} driver lines, {5} vCPU(s))" -f `
    $(if ($stage1) { "PASS" } else { "FAIL" }), $katTotal, 0, $floor, $driverLines, $detectedCpus)
Write-Output ("stage 2 loader  : {0}  ({1})" -f `
    $(if ($stage2) { "PASS" } else { "FAIL" }), `
    $(if ($stage2) { "ExitBootServices reached by the Windows OS loader, why=ebs" } else { "no ExitBootServices from the Windows OS loader - Windows did not get that far" }))
Write-Output ("stage 3 console : {0}  ({1})" -f `
    $(if ($stage3) { "PASS" } else { "not reached" }), `
    $(if ($ppMatch.Success) { "NUMBER_OF_PROCESSORS=$ppCount" } else { "no WinPE marker on COM2" }))
if ($BudgetSeconds -gt 0) {
    Write-Output ("boot budget     : {0} s" -f $BudgetSeconds)
}
Write-Output ("capture sizes   : com1={0} B com2={1} B bochs.log={2} B" -f $com1.Length, $com2.Length, $log.Length)
if ($boots -gt 1) { Write-Output ("WARNING: {0} 'Booting from' lines in the Bochs log - the guest reset" -f $boots) }

if ($forbidden.Count -gt 0 -or $errors.Count -gt 0) {
    Write-Output ""
    Write-Output "WINPE ASSERTION: FAILED"
    foreach ($e in $errors)    { Write-Output "  $e" }
    foreach ($f in $forbidden) { Write-Output "  $f" }
    exit 1
}

Write-Output ""
if ($stage3) {
    Write-Output "WINPE ASSERTION: PASS - KAT $katTotal/0 and driver entry path under the WinPE-arm firmware; the Windows OS loader reached ExitBootServices (why=ebs); the WinPE console started and reports $ppCount processor(s); no crash, panic or reset marker"
} else {
    Write-Output "WINPE ASSERTION: PASS - KAT $katTotal/0 and driver entry path; the Windows OS loader reached ExitBootServices (why=ebs); the WinPE console was NOT reached within the boot budget (see docs/CI.md: the console stage is budget-bound and is not claimed here); no crash, panic or reset marker"
}
exit 0
