# Assertion for the Windows-guest (WinPE) arm - see docs/CI.md.
#
# This is a *separate* script from assert-rig.ps1 on purpose: the rig asserts a
# CI-only launcher's ExitBootServices handoff, while this arm has no launcher at
# all.  The firmware embeds the driver and nothing else, so:
#
#   stage 1 driver    the driver loads, the KAT battery runs to 0 failures and
#                     the entry path reaches the deferred launch gate.
#   stage 2 bootmgr   the firmware's BDS finds the WinPE disk this arm built
#                     and starts the Windows Boot Manager from it.  This is
#                     OVMF's own console text on COM2 (the BDS boot-option
#                     lines), i.e. evidence from outside our driver.
#   stage 3 loader    ExitBootServices is called and the driver reports
#                     why=ebs.  In this guest the only component that can call
#                     it is Windows' own OS loader (winload.efi) - there is no
#                     CI launcher and the firmware never calls it.
#   stage 4 console   WinPE user mode writes WINPE-CONSOLE-REACHED and its own
#                     processor count to COM2 from startnet.cmd.
#
# The gate is stages 1-2 by default, which is what this arm has measured on the
# hosted runner.  -RequireLoader makes stage 3 mandatory and -RequireConsole
# makes stage 4 mandatory; the workflow exposes both as dispatch inputs.  Every
# stage that is observed is asserted (a console marker without the processor
# count fails), and a stage that is not observed is reported as "not reached"
# rather than asserted.  Nothing here is claimed unless it is in the capture.
#
#   powershell -File .github\scripts\assert-winpe.ps1 `
#       -Com1 out\winpe\com1.out -Com2 out\winpe\com2.out `
#       -BochsLog out\winpe\bochs.log -KatAudit out\winpe\kat-audit.txt `
#       -ExpectedCpus 1 [-RequireLoader] [-RequireConsole]

param(
    [Parameter(Mandatory = $true)][string]$Com1,
    [Parameter(Mandatory = $true)][string]$Com2,
    [Parameter(Mandatory = $true)][string]$BochsLog,
    [string]$KatAudit = "",
    [int]$ExpectedCpus = 0,
    # The guest's own processor count can differ from the machine's: the AMD-V
    # launch pins the guest's MADT to the BSP, so WinPE reports 1 while the
    # driver detects 2.  0 means "same as ExpectedCpus".
    [int]$ExpectedGuestCpus = 0,
    # VMX (the Intel arms) or SVM (turion64_tyler).  The two backends do not
    # print the same entry/launch lines, and the AMD entry returns before the
    # VT-x machine model, so its verbose guest self-test never runs.
    [ValidateSet("VMX", "SVM")]
    [string]$Backend = "VMX",
    [switch]$RequireLoader,
    [switch]$RequireConsole,
    [int]$BudgetSeconds = 0
)

$ErrorActionPreference = "Stop"

$errors    = New-Object System.Collections.Generic.List[string]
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
if ($Backend -eq "SVM") {
    #
    # The AMD-V entry path: no VMCS, no VMLAUNCH, and the VT-x machine model
    # (with the verbose guest self-test it runs) is never entered.  The
    # positive evidence is the SVM install, the identity-map proof and the
    # deferred launch arm; stage 3 below proves the launch itself.
    #
    $vmxOk = Need "AMD-V backend installed"     $com2 'the SVM backend is INSTALLED'
    Need "AMD: gate selected SVM"               $com2 '\[Sse42Hv\] backend: gate SELECTED=SVM' | Out-Null
    Need "AMD: identity map proved"             $com2 'SVM identity map: PASS' | Out-Null
    Need "AMD: deferred launch armed"           $com2 'SVM: deferred launch ARMED' | Out-Null
    Forbid "AMD: no VMX initialisation"         $com2 'initialising VMX'
    Forbid "AMD: no VMLAUNCH"                   $com2 'VMLAUNCH'
    $selfTestOk = $true
} else {
    $vmxOk      = Need "driver VMX initialisation" $com2 '\[Sse42Hv\] initialising VMX'
    $selfTestOk = Need "verbose guest self-test"   $com2 '\[Sse42Hv\] === GUEST SELF-TEST PASSED'
}
Forbid "guest self-test failure"    $com2 'GUEST SELF-TEST FAILED'

$cpuMatch = [regex]::Match($com2, '\[Sse42Hv\] detected (\d+) logical CPU\(s\)')
$detectedCpus = if ($cpuMatch.Success) { [int]$cpuMatch.Groups[1].Value } else { 0 }
$cpuOk = $true
if ($ExpectedCpus -gt 0 -and $cpuMatch.Success -and $detectedCpus -ne $ExpectedCpus) {
    $errors.Add("CPU COUNT: the driver detected $detectedCpus logical CPU(s), the arm configures $ExpectedCpus")
    $cpuOk = $false
}

$driverLines = ([regex]::Matches($com2, '(?m)^\[Sse42Hv\]')).Count
$truncated = $driverLines -lt 10
if ($truncated) {
    $errors.Add("driver log looks truncated: only $driverLines '[Sse42Hv]' lines")
}
$stage1 = $katOk -and $bannerOk -and $vmxOk -and $selfTestOk -and $cpuOk -and (-not $truncated)

# ---------------------------------------------------------------------------
# stage 2: the firmware started the Windows Boot Manager from the disk this
# arm built.  OVMF's console is on COM2 (PcdSerialRegisterBase=0x2F8) and BDS
# prints the boot option it is starting there, including the device path - so
# this line both proves the handoff to bootmgfw.efi and names our ATA disk.
# ---------------------------------------------------------------------------
$bootMgrMatch = [regex]::Match($com2, 'BdsDxe: starting Boot\d+ "([^"]*)" from ([^\r\n]*)')
$stage2 = $bootMgrMatch.Success
if (-not $stage2) {
    $errors.Add("MISSING: OVMF 'BdsDxe: starting Boot...' on COM2 - BDS never started a boot option from the WinPE disk")
}

# ---------------------------------------------------------------------------
# stage 3: the Windows OS loader called ExitBootServices.
# ---------------------------------------------------------------------------
# These are reported, not gated: stage 3 is optional unless -RequireLoader is
# passed (the arm's measured depth is stages 1-2).
$ebsLine  = $com2 -match '\[Sse42Hv\] ExitBootServices: host state is in reserved memory'
$ebsWhy   = $com2 -match 'exit-summary why=ebs'
$launchOk = if ($Backend -eq "SVM") {
    # On AMD the proof that VMRUN took the guest is the launch's first #VMEXIT
    # line plus the handoff; there is no VMLAUNCH to look for.
    ($com2 -match 'SVM: ExitBootServices handoff') -and
    ($com2 -match 'SVM: launch guest.s first #VMEXIT code=0x')
} else {
    $com2 -match '\[Sse42Hv\] launching BSP guest \(VMLAUNCH, deferred\)'
}
$stage3 = $stage1 -and $stage2 -and $ebsLine -and $ebsWhy -and $launchOk

# ---------------------------------------------------------------------------
# stage 4: WinPE user mode.  startnet.cmd writes both markers to COM2; the
# processor count is WinPE's NUMBER_OF_PROCESSORS, which Windows derives from
# KeNumberProcessors - the guest's own view of the machine, not the driver's.
# ---------------------------------------------------------------------------
$consoleSeen = $com2 -match 'WINPE-CONSOLE-REACHED'
$ppMatch     = [regex]::Match($com2, 'WINPE-NUMBER-OF-PROCESSORS=(\d+)')
$ppCount     = if ($ppMatch.Success) { [int]$ppMatch.Groups[1].Value } else { -1 }
$guestCpus   = if ($ExpectedGuestCpus -gt 0) { $ExpectedGuestCpus } else { $ExpectedCpus }

if ($consoleSeen) {
    if (-not $ppMatch.Success) {
        $errors.Add("MISSING: 'WINPE-NUMBER-OF-PROCESSORS=<N>' - the WinPE console marker arrived without the processor count")
    } elseif ($guestCpus -gt 0 -and $ppCount -ne $guestCpus) {
        $errors.Add("WINPE CPU COUNT: WinPE reports NUMBER_OF_PROCESSORS=$ppCount, the arm configures $guestCpus for the guest")
    }
    if ($detectedCpus -gt 0 -and $ppCount -gt 0 -and $ppCount -ne $detectedCpus) {
        $errors.Add("CPU COUNT MISMATCH: the driver saw $detectedCpus CPU(s), WinPE reports $ppCount")
    }
}
$stage4 = $consoleSeen -and $ppMatch.Success

# ---------------------------------------------------------------------------
# Forbidden: every marker the project treats as a failed boot, plus the failure
# modes this arm exists to catch.
# ---------------------------------------------------------------------------
Forbid "triple fault"            $com2 'GUEST TRIPLE FAULT|triple fault'
Forbid "VM-entry failure"        $com2 'VM-entry failure'
Forbid "FATAL-HALT"              $com2 'FATAL-HALT'
# The driver refuses a machine description it cannot survive (no FADT/DSDT/PM1a
# port -> S3 untrusted) and halts at POST 0xE3.  In this arm that means the
# firmware handed the guest no ACPI tables (see the fw_cfg note in winpe.yml)
# and Windows never starts; it is a fail-stop, not a boot.
Forbid "fail-closed refusal"     $com2 'FAIL-CLOSED'
Forbid "MSR-UNKNOWN-GP"          $com2 'MSR-UNKNOWN-GP'
Forbid "launch gate refusal"     $com2 'launch gate: (REFUSING|refusing)'
Forbid "BSP launch failure"      $com2 '\[Sse42Hv\] BSP launch failed'
Forbid "VmxInitialize failure"   $com2 'VmxInitialize failed'
Forbid "copy-sync drift"         $com2 'COPY-SYNC: .*drifted'
# Bochs reports a guest-issued ACPI power-off as a panic and then exits; that is
# the guest choosing to power off, not a hypervisor failure, so it is allowed
# and every other panic is not.
$panicEvents = @([regex]::Matches($log, '(?m)^.*>>PANIC<<.*$') |
                 Where-Object { $_.Value -notmatch 'ACPI control: soft power off' })
if ($panicEvents.Count -gt 0) {
    $forbidden.Add("FORBIDDEN: bochs panic  ($($panicEvents[0].Value.Trim()))")
}
Forbid "bochs triple fault"      $log  'triple fault|VM-entry failure'
Forbid "bochs reset"             $log  'BX_RESET|machine reset'
$boots = ([regex]::Matches($log, 'Booting from')).Count

# ---------------------------------------------------------------------------
# Gate and report.
# ---------------------------------------------------------------------------
$gateFailed = ($errors.Count -gt 0) -or ($forbidden.Count -gt 0)
if ($RequireLoader -and -not $stage3) {
    $why = if (-not $ebsLine) { "no '[Sse42Hv] ExitBootServices: host state is in reserved memory'" }
           elseif (-not $ebsWhy) { "no 'exit-summary why=ebs'" }
           elseif (-not $launchOk) { "no deferred-launch line" }
           else { "stage 1 or 2 failed" }
    $errors.Add("MISSING: stage 3 (Windows loader ExitBootServices) - -RequireLoader was passed, $why")
    $gateFailed = $true
}
if ($RequireConsole -and -not $stage4) {
    $errors.Add("MISSING: stage 4 (WinPE console marker) - -RequireConsole was passed")
    $gateFailed = $true
}

$cpuText = if ($detectedCpus -gt 0) { "$detectedCpus vCPU(s)" } else { "no CPU line" }
$bootMgrText = if ($stage2) { $bootMgrMatch.Groups[1].Value.Trim() } else { '-' }

Write-Output ""
Write-Output "=== Windows guest stage report ==="
Write-Output ("stage 1 driver    : {0}  (KAT {1}/{2}, floor {3}, {4} driver lines, {5})" -f `
    $(if ($stage1) { "PASS" } else { "FAIL" }), $katTotal, 0, $floor, $driverLines, $cpuText)
Write-Output ("stage 2 bootmgr   : {0}  ({1})" -f `
    $(if ($stage2) { "PASS" } else { "FAIL" }), `
    $(if ($stage2) { "BDS started '$bootMgrText' from the WinPE disk" } else { "BDS started no boot option" }))
Write-Output ("stage 3 loader    : {0}  ({1})" -f `
    $(if ($stage3) { "PASS" } else { "not reached" }), `
    $(if ($stage3) { "ExitBootServices reached by the Windows OS loader, why=ebs" } else { "no ExitBootServices from the Windows OS loader" }))
Write-Output ("stage 4 console   : {0}  ({1})" -f `
    $(if ($stage4) { "PASS" } else { "not reached" }), `
    $(if ($ppMatch.Success) { "NUMBER_OF_PROCESSORS=$ppCount" } else { "no WinPE marker on COM2" }))
Write-Output ("required now      : stage 1-2{0}{1}" -f `
    $(if ($RequireLoader) { ", stage 3" } else { "" }), $(if ($RequireConsole) { ", stage 4" } else { "" }))
if ($BudgetSeconds -gt 0) { Write-Output ("boot budget       : {0} s" -f $BudgetSeconds) }
Write-Output ("capture sizes     : com1={0} B com2={1} B bochs.log={2} B" -f $com1.Length, $com2.Length, $log.Length)
if ($boots -gt 1) { Write-Output ("WARNING: {0} 'Booting from' lines in the Bochs log - the guest reset" -f $boots) }

if ($gateFailed) {
    Write-Output ""
    Write-Output "WINPE ASSERTION: FAILED"
    foreach ($e in $errors)    { Write-Output "  $e" }
    foreach ($f in $forbidden) { Write-Output "  $f" }
    exit 1
}

Write-Output ""
$deepest = if ($stage4) { "the WinPE console started and reports $ppCount processor(s)" }
           elseif ($stage3) { "the Windows OS loader reached ExitBootServices (why=ebs); the console stage is out of the boot budget" }
           else { "the Windows Boot Manager was started from the WinPE disk; the loader/console stages are out of the boot budget (see docs/CI.md: stages 3-4 are budget-bound and are not claimed here)" }
Write-Output "WINPE ASSERTION: PASS - KAT $katTotal/0 and driver entry path; $deepest; no crash, panic or reset marker"
exit 0
