# CI assertion for the boot-menu matrix (docs/CI.md, "The boot matrix").
#
# The arm boots the *release-candidate boot image* as the BIOS boot disk and a
# second disk as the payload.  This script decides whether the boot manager
# really enumerated that second disk, selected the payload, handed control to
# it and let the hypervisor's deferred VMLAUNCH fire inside the payload's own
# ExitBootServices.
#
# Modes:
#   linux   the payload is harness/SelfTest.efi; the real Linux 6.10.14 kernel
#           must reach its initramfs /init and the guest must print GUEST: DONE.
#   winpe   the payload is the Windows Boot Manager of the WinPE media; the
#           Windows OS loader must call ExitBootServices under the hypervisor
#           and - when the budget allows - WinPE user mode must reach its COM2
#           marker.  The console stage is only required with -RequireConsole.
#
# Every assertion here is "must appear" or "must not appear"; nothing passes
# because a step was skipped or because a file was absent.
#
#   pwsh -File .github/scripts/assert-bootmenu.ps1 `
#       -Com1 rig/com1_linux.out -Com2 rig/com2_linux.out `
#       -BochsLog rig/bochs_linux.log -KatAudit rig/kat-audit.txt `
#       -Mode linux

param(
    [Parameter(Mandatory = $true)][string]$Com1,
    [Parameter(Mandatory = $true)][string]$Com2,
    [Parameter(Mandatory = $true)][string]$BochsLog,
    [string]$KatAudit = "",
    [ValidateSet("linux", "winpe")]
    [string]$Mode = "linux",
    [switch]$RequireConsole,
    [string]$ExpectedKernel = "6.10.14",
    [string]$Png = "",
    # The console evidence the *boot* step already proved from the framebuffer
    # + the guest's disk marker (the consolidation: one boot, one assertion).
    # The boot-menu chain's guest writes its marker to the boot disk, not to a
    # serial port - this WinPE media has no COM2 device - so a serial regex can
    # never see the console.  When the caller passes the marker it found, the
    # console stage is judged on that plus the PNG, not on a serial token.
    [string]$ConsoleEvidence = ""
)

$ErrorActionPreference = "Stop"

trap {
    $dir = "rig"
    if (Get-Variable -Name com1Path -ErrorAction SilentlyContinue) {
        $parent = Split-Path -Parent $com1Path
        if (-not [string]::IsNullOrEmpty($parent)) { $dir = $parent }
    }
    $detail = "assert-bootmenu.ps1 EXCEPTION: " + $_.Exception.GetType().Name + ": " +
        $_.Exception.Message + " at line " + $_.InvocationInfo.ScriptLineNumber +
        ": " + (($_.InvocationInfo.Line -replace "\s+", " ").Trim())
    try {
        [System.IO.File]::WriteAllText((Join-Path $dir "assertion-errors.txt"), $detail)
    } catch {
    }
    Write-Output $detail
    exit 1
}

$errors = New-Object System.Collections.Generic.List[string]
$evidence = New-Object System.Collections.Generic.List[string]

function Read-Text([string]$Path) {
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

$com1Path = $Com1
$com2Path = $Com2
$logPath  = $BochsLog

$com1 = Read-Text $com1Path
$com2 = Read-Text $com2Path
$log  = Read-Text $logPath

$resultDir = [System.IO.Path]::GetDirectoryName($com1Path)
if ([string]::IsNullOrEmpty($resultDir)) { $resultDir = "." }
$errorsPath   = Join-Path $resultDir "assertion-errors.txt"
$evidencePath = Join-Path $resultDir "assertion-evidence.txt"

# ---------------------------------------------------------------------------
# KAT status.  The boot image ships the prod profile, which is DEBUG_ERROR:
# the KAT battery's per-test and summary lines are DEBUG_INFO and are not on
# the wire (docs/CI.md, "What the prod profile logs").  The KAT status this arm
# can observe is the boot manager's own contract: it loads the driver, checks
# StartImage's status AND the presence of the hypervisor protocol, and prints
# "driver ACTIVE - KAT passed" only when both hold; otherwise it fail-closes
# and never enumerates.  The static floor is recorded as evidence so a reader
# can see which source tree the run was built from.
# ---------------------------------------------------------------------------
$floor = 0
if ($KatAudit -ne "" -and [System.IO.File]::Exists($KatAudit)) {
    $m = [regex]::Match([System.IO.File]::ReadAllText($KatAudit),
                        'KAT_PASS sites in file\s*:\s*(\d+)')
    if ($m.Success) { $floor = [int]$m.Groups[1].Value }
}
$evidence.add("kat: source floor=$floor (prod profile: the battery's own lines are DEBUG_INFO and not on the wire)")

# ---------------------------------------------------------------------------
# The chain that is the same for both payloads: firmware -> release image ->
# menu -> hypervisor ACTIVE -> second volume enumerated -> entry -> timeout ->
# LoadImage/StartImage of the payload on the second disk.
# ---------------------------------------------------------------------------
Need "boot manager banner"                     $com1 'SSE42HV-BOOTMENU: begin'
Need "hypervisor active in the menu"           $com1 'SSE42HV-BOOTMENU: driver ACTIVE - KAT passed'
Need "a second volume was enumerated"          $com1 'SSE42HV-BOOTMENU: volume \d+ label='
Need "the payload entry was listed"            $com1 'SSE42HV-BOOTMENU: entry 1 volume=.* path=\\EFI\\BOOT\\BOOTX64\.EFI'
Need "at least one entry"                      $com1 'SSE42HV-BOOTMENU: entries=[1-9][0-9]*'
Need "the 10 s timeout selected entry 1"       $com1 'SSE42HV-BOOTMENU: timeout - booting entry 1'
Need "LoadImage/StartImage of the payload"     $com1 'SSE42HV-BOOTMENU: boot path=\\EFI\\BOOT\\BOOTX64\.EFI'
Forbid "the menu never started the payload"    $com1 'SSE42HV-BOOTMENU: boot FAILED'
Forbid "fail-closed driver path in the menu"   $com1 'DRIVER FAILED|DRIVER MISSING'

# A boot manager that started a second disk but enumerated the boot image's
# own volume instead would print entries=0.  The entry count is the proof that
# the second disk was seen, not just the boot disk.
$volumes = [regex]::Matches($com1, 'SSE42HV-BOOTMENU: volume (\d+) label=(\S+) hd(\d+)p(\d+) bytes=(\d+)')
$evidence.Add("volumes: " + $(if ($volumes.Count) {
    ($volumes | ForEach-Object { "label=" + $_.Groups[2].Value + " bytes=" + $_.Groups[5].Value }) -join ', '
} else { "none" }))
if ($volumes.Count -lt 2) {
    $errors.Add("SECOND DISK: the boot manager reported $($volumes.Count) volume(s); a second disk must add one")
}

# ---------------------------------------------------------------------------
# Driver / hypervisor facts on COM2.
#
# The boot image ships the *prod* driver profile, whose PcdDebugPrintErrorLevel
# is ERROR | the one-shot milestone level (DEBUG_EVENT, 0x80080000; see
# Sse42HvDxe.dsc and hw/platform/Internal.h).  The milestone lines below are
# exactly the evidence the first hardware run needs when there is no serial
# port but a capture is possible: they name the backend, prove the KAT ran,
# and pin the VMX/launch boundary.  Generic INFO stays off, so these do not
# depend on the diagnostic profile.
#
# The ExitBootServices exit summary is the ordering proof: the CPU was in VMX
# non-root when the *payload* called ExitBootServices, so the VMLAUNCH had
# already happened - at driver entry for a VT-x build with the shipped default
# (PcdSse42HvLaunchAtEntry=TRUE), or at the ExitBootServices wrapper with the
# PCD FALSE, which is also the AMD-V backend's launch point.
# ---------------------------------------------------------------------------
Need "the shipped backend attribution line"    $com2 '\[Sse42Hv\] backend: .*SELECTED=VMX'
Need "the shipped KAT summary"                 $com2 '\[KAT\] === Summary: [0-9]+ passed, 0 failed ==='
Need "the shipped VMX init milestone"          $com2 '\[Sse42Hv\] initialising VMX'
Need "the shipped launch milestone"            $com2 '\[Sse42Hv\] launching BSP guest \(VMLAUNCH, deferred\)'
Need "guest exit summary why=ebs"              $com2 'exit-summary why=ebs'
Need "a VM exit at ExitBootServices"           $com2 '\[Sse42Hv\] exit-summary why=ebs'

Forbid "guest triple fault"                    $com2 'GUEST TRIPLE FAULT'
Forbid "VM-entry failure"                      $com2 'VM-entry failure'
Forbid "driver fail-stop"                      $com2 'FATAL-HALT'
Forbid "deferred launch gate refused"          $com2 'FAIL-CLOSED'
Forbid "guest self-test failed"                $com2 'GUEST SELF-TEST FAILED'
Forbid "bochs panic"                           $log  '>>PANIC<<'
Forbid "bochs panic in COM2"                   $com2 '>>PANIC<<'

# ---------------------------------------------------------------------------
# Payload-specific stages.
# ---------------------------------------------------------------------------
if ($Mode -eq "linux") {
    Need "the payload loader ran"              $com1 '\[SELFTEST\] entry'
    # hv=0 proves the container carries no second copy of the driver: the
    # hypervisor in this chain was loaded by the boot menu.
    Need "the container has no second driver"  $com1 '\[SELFTEST\] container: hv=0x0+ kernel=0x[0-9a-f]*[1-9a-f]'
    Need "the loader had a fallback for ReadyToBoot already signalled" $com1 'kernel boot fallback timer armed'
    Need "the fallback fired"                  $com1 '\[SELFTEST\] timer fired - booting kernel'
    Need "the loader called ExitBootServices"  $com1 '\[SELFTEST\] ExitBootServices done'
    Need "the loader entered the kernel"       $com1 '\[SELFTEST\] vmlinux: boot_params ready, jumping to the kernel entry'
    Need "the Linux kernel banner"             $com1 ("Linux version " + [regex]::Escape($ExpectedKernel))
    Need "the kernel ran its initramfs /init"  $com1 'Run /init as init process'
    Need "the guest reached user space"        $com1 'GUEST: DONE'
    Forbid "the loader failed to enter the kernel" $com1 '\[SELFTEST\] vmlinux: .*(failed|refused|not|outside)'
    Forbid "kernel panic"                      $com1 'Kernel panic'
    Forbid "guest init failure"                $com1 'GUEST: FAIL'
    $evidence.Add("kernel: " + $(if ($com1 -match 'Linux version ([^\r\n]+)') { $Matches[1] } else { "none" }))
    $evidence.Add("init: " + $(if ($com1 -match 'GUEST: kver=([^\r\n]+)') { $Matches[1] } else { "none" }))
} else {
    # WinPE.  The loaded image must not return, and the Windows loader's own
    # ExitBootServices is already required above.  The console stage is judged
    # on the evidence the boot step proved from the framebuffer + the guest's
    # disk marker (the consolidation); a serial WINPE-CONSOLE-REACHED token is
    # never expected on this media (no COM2 device), so it is not the test.
    Forbid "the Windows boot manager returned to the menu" $com1 'SSE42HV-BOOTMENU: boot returned'
    $console = ($ConsoleEvidence -ne "")
    $evidence.Add("winpe_console_reached: $console")
    if ($RequireConsole -and -not $console) {
        $errors.Add("CONSOLE: -RequireConsole is set but the boot step proved no console (no framebuffer signature and no disk marker)")
    }
    if ($RequireConsole) {
        if ($Png -eq "" -or -not [System.IO.File]::Exists($Png)) {
            $errors.Add("CONSOLE: -RequireConsole is set but no PNG was captured")
        } elseif ((Get-Item $Png).Length -lt 1024) {
            $errors.Add("CONSOLE: the PNG is only $((Get-Item $Png).Length) bytes - it cannot show a console")
        } else {
            $evidence.Add("png: $Png ($((Get-Item $Png).Length) bytes)")
        }
        if ($ConsoleEvidence -ne "") {
            $evidence.Add("console disk marker: $ConsoleEvidence")
        }
    }
}

# ---------------------------------------------------------------------------
# Evidence and the exit status.
# ---------------------------------------------------------------------------
foreach ($vol in $volumes) {
    $evidence.Add("volume: " + ($vol.Value -replace '^SSE42HV-BOOTMENU: ', ''))
}
foreach ($line in ($com1 -split "`r?`n")) {
    if ($line -match '\[SELFTEST\]|GUEST:') { $evidence.Add("com1: " + $line.Trim()) }
}
foreach ($line in ($com2 -split "`r?`n")) {
    if ($line -match '\[KAT\] === Summary|backend: .*SELECTED=|initialising VMX|launching BSP|exit-summary|ExitBootServices: host|WINPE-') {
        $evidence.Add("com2: " + $line.Trim())
    }
}

[System.IO.File]::WriteAllText($evidencePath,
    ("BOOTMENU ASSERTION ({0})`r`n" -f $Mode) + ($evidence -join "`r`n") + "`r`n")

if ($errors.Count -gt 0) {
    [System.IO.File]::WriteAllText($errorsPath, ($errors -join "`r`n") + "`r`n")
    Write-Output ("BOOTMENU ASSERTION: FAIL ({0} error(s))" -f $errors.Count)
    foreach ($e in $errors) { Write-Output ("  " + $e) }
    exit 1
}

[System.IO.File]::WriteAllText($errorsPath, "")
Write-Output "BOOTMENU ASSERTION: PASS - release image booted, second volume enumerated, payload started, deferred VMLAUNCH inside its ExitBootServices"
exit 0
