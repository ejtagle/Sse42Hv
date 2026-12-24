# CI rig assertion (see docs/CI.md).
#
# Reads the two serial captures and the Bochs log and decides whether the
# emulated boot did what the workflow claims.  It is deliberately strict about
# markers and deliberately *not* strict about a hard-coded KAT total: the
# total is read from the run and checked against the number of KAT_PASS sites
# in the source, so adding a KAT does not require editing this file.
#
# Modes:
#   launcher      the original arm: no guest OS, CiLauncher halts after a
#                 bounded CPUID workload and prints the hypervisor's own vendor
#                 leaf.
#   linux-2cpu    harness/SelfTest boots the Linux guest; the guest must report
#                 two processors and both online.
#   linux-x2apic  same guest on the x2APIC firmware profile; the guest must
#                 report that the kernel is using x2APIC and that the APIC
#                 table is x2APIC-only.
#   linux-s3      same guest with S3_ARM=1 on the xAPIC+S3 firmware; the guest
#                 must request ACPI S3, the hypervisor must run its park /
#                 re-arm chain, the machine must resume, and cpu1 must be back
#                 online.
#   linux-x2apic-s3  the same S3 guest on the x2APIC platform profile; combines
#                 the linux-x2apic evidence with the linux-s3 milestones.
#   vtx-s3-legacy the VT-x S3 cycle on the LEGACY FACS wake-chain branch (a
#                 firmware with no PI S3 stack, the shipping board's condition):
#                 the guest publishes its own waking vector, the SLP_EN trap
#                 stashes and patches both FACS fields, the real OUT sleeps, the
#                 reset starts at the driver's stub, VMX is rebuilt, the AP is
#                 re-parked and the guest is entered at its own vector in VM86.
#   vtx-s3-pi     the same cycle on the PI boot-script branch: OVMF's S3 resume
#                 replays the boot script, calls the registered dispatch entry
#                 (S3VmxReArm), which rebuilds VMX, re-parks the APs and
#                 re-launches the BSP; OVMF then transfers to the guest's own
#                 FACS waking vector, which runs under the hypervisor.
#   svm-linux     a real Linux guest on the AMD-V backend (turion64_tyler).
#                 The driver installs SVM, proves the host identity map,
#                 VMRUNs at ExitBootServices, and the kernel boots from the
#                 loader's boot_params.  The SVM launch pins the guest's MADT
#                 to the BSP (hw/svm/SvmAp.c), so the guest runs on ONE CPU
#                 and the arm asserts that, not two: the two-CPU claim needs
#                 AP virtualization the SVM backend does not have yet.
#   svm-linux-s3  the same guest with S3_ARM=1 on the AMD-V backend through
#                 the FACS wake chain the AMD path owns (SvmS3.c): the SLP_EN
#                 trap, both FACS fields stashed/patched, the real OUT, the
#                 reset, VM_CR/EFER.SVME/VM_HSAVE_PA re-armed, the APs
#                 re-parked and the guest entered at its own stashed vector.
#
#   powershell -File .github\scripts\assert-rig.ps1 `
#       -Com1 out\ci-rig\com1.out -Com2 out\ci-rig\com2.out `
#       -BochsLog out\ci-rig\bochs.log -KatAudit out\ci-rig\kat-audit.txt `
#       -Mode linux-s3

param(
    [Parameter(Mandatory = $true)][string]$Com1,
    [Parameter(Mandatory = $true)][string]$Com2,
    [Parameter(Mandatory = $true)][string]$BochsLog,
    [string]$KatAudit = "",
    [ValidateSet("launcher", "linux-2cpu", "linux-x2apic", "linux-x2apic-s3", "linux-s3",
                 "vtx-s3-legacy", "vtx-s3-pi",
                 "svm-linux", "svm-linux-s3")]
    [string]$Mode = "launcher"
)

$ErrorActionPreference = "Stop"

#
# A terminating error before the result files are written would leave the
# workflow with nothing but an exit code.  Record the exception where the
# always-run annotation step reads it.  ($IsLinux/$IsWindows are read-only
# automatic variables in PowerShell 7 - never assign to them.)
#
trap {
    $dir = "rig"
    if (Get-Variable -Name com1Path -ErrorAction SilentlyContinue) {
        $parent = Split-Path -Parent $com1Path
        if (-not [string]::IsNullOrEmpty($parent)) { $dir = $parent }
    }
    $detail = "assert-rig.ps1 EXCEPTION: " + $_.Exception.GetType().Name + ": " +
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
$launcherMode  = $Mode -eq "launcher"
$s3LaunchMode  = $Mode -in @("vtx-s3-legacy", "vtx-s3-pi")
$svmMode       = $Mode -in @("svm-linux", "svm-linux-s3")
$linuxMode     = (-not $launcherMode) -and (-not $s3LaunchMode)
$expectedCpus  = if ($linuxMode -or $s3LaunchMode) { 2 } else { 1 }
# The 2026-12-13 SVM AP work: when the AP park/start path is armed the launch
# advertises every pre-staged CPU and each AP is started by the OS's own SIPI
# under SVM (hw/svm/SvmAp.c), so the AMD arms are 2-CPU arms like the Intel
# ones.  The one-CPU fallback still exists for a machine where the AP path
# cannot be armed; the assertions below require the 2-CPU answer because a rig
# that silently fell back would hide the feature.
$guestCpus     = 2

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

# A milestone that must occur once per S3 cycle: the repeated-cycle arms
# require AtLeast occurrences, so a hypervisor that stops re-arming after the
# first resume fails here instead of passing on a stale first-cycle line.
function NeedCount([string]$What, [string]$Text, [string]$Pattern, [int]$AtLeast) {
    $n = [regex]::Matches($Text, $Pattern).Count
    if ($n -lt $AtLeast) {
        $errors.Add("MISSING: $What  (pattern: $Pattern occurred $n time(s), need at least $AtLeast)")
    }
}

# PowerShell variables are case-insensitive: the old script reused the
# parameter names as the capture text ($com1 = Read-Text $Com1), which is
# harmless only until something needs the path again.  Keep the paths in
# distinct names.
$com1Path = $Com1
$com2Path = $Com2
$logPath  = $BochsLog

$com1 = Read-Text $com1Path
$com2 = Read-Text $com2Path
$log  = Read-Text $logPath

# ---------------------------------------------------------------------------
# The guest's init and the kernel share COM1 (`console=ttyS0,115200n8`), so a
# kernel printk can land in the middle of a guest line and split a marker.  It
# happens: run 48085999716, COM1 -
#
#   GUEST: entry bui[    5.844722] input: PS/2 Generic Mouse as ...
#   ld=2cpu
#
# and the arm went red on "MISSING: guest banner" although the guest had
# booted and printed it.  Guest markers are therefore matched against a copy
# of COM1 with the kernel's timestamped spans - and the newline that belongs
# to them - removed, which rejoins the guest's own bytes exactly as it wrote
# them.  Kernel and loader markers are still matched against the raw capture.
# ---------------------------------------------------------------------------
$com1Guest = [regex]::Replace($com1, '\[\s*\d+\.\d+\][^\r\n]*\r?\n?', '')
$com1Guest = [regex]::Replace($com1Guest, '(?m)^\s*\d+\.\d+\][^\r\n]*\r?\n?', '')

# Result files read by the always-run "Publish the assertion result" step.
# They are written unconditionally so a red job names its stop point even if
# this process is killed or the workflow-command parsing misses a line.
$resultDir = [System.IO.Path]::GetDirectoryName($com1Path)
if ([string]::IsNullOrEmpty($resultDir)) { $resultDir = "." }
$errorsPath   = Join-Path $resultDir "assertion-errors.txt"
$evidencePath = Join-Path $resultDir "assertion-evidence.txt"

# ---------------------------------------------------------------------------
# The KAT total.  The run prints "[KAT] === Summary: N passed, M failed ===".
# The static KAT_PASS site count is the floor: the KAT_PCMPXSTR_GROUP macro is
# one call site that expands to six runtime labels, so N is >= the site count
# (269 vs 265 at the last measurement).  This asserts both "the whole battery
# ran" and "nothing failed" without pinning a total that a new KAT would
# invalidate.
#
# The AMD-V arms do not run it and must not be asserted to.  The battery is a
# VT-x machine-model harness (it drives the VMCS-backed paging provider and
# leaves state the SVM launch does not expect); the AMD entry path installs the
# SVM backend and defers the launch, and calling EmulatorKAT() there was
# measured to stall the arm (13 min where the same arm without it stopped at
# 26 s) and was reverted.  Requiring the line here would be an assertion that
# can never pass.  The AMD arms' instruction-level evidence is the guest
# itself: the identity-map test, VMRUN, the kernel, /init and its syscalls,
# and GUEST: DONE.  "KAT not run on this back-end" is the honest statement,
# not a pass.
# ---------------------------------------------------------------------------
$katTotal = 0
if ($svmMode) {
    $katNotApplicable = $true
    Write-Output "KAT: not required for mode $Mode (VT-x machine-model battery; the AMD entry path does not run it - see docs/CI.md)"
} else {
$katMatch = [regex]::Match($com2, '\[KAT\] === Summary: (\d+) passed, (\d+) failed ===')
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
}

# ---------------------------------------------------------------------------
# The driver banner / entry path (all DEBUG_INFO on COM2).  The CPU count is
# part of the claim: 1 vCPU for the original launcher arm, 2 for every Linux
# arm (S3 must exercise the AP park/re-arm path, not a single-CPU resume).
# ---------------------------------------------------------------------------
if (-not $svmMode) { Need "KAT harness begin"            $com2 '\[KAT\] === Emulator KAT harness begin ===' }
Need "driver CPU detection line"    $com2 ("\[Sse42Hv\] detected " + $expectedCpus + " logical CPU\(s\)")
if ($svmMode) {
    #
    # The AMD-V launch path.  It has no VMCS and no VMLAUNCH, so asserting the
    # VT-x lines here would fail on a correct AMD boot; the positive proof is
    # the SVM install, the identity-map test, the deferred launch arm and the
    # handoff line, plus the guest itself in the Linux section below.
    #
    Need "AMD: the gate selected SVM"      $com2 '\[Sse42Hv\] backend: gate SELECTED=SVM'
    Need "AMD: no VMX entry"               $com2 'VMX-entry-calls=0'
    Need "AMD: the backend installed"      $com2 'the SVM backend is INSTALLED'
    Need "AMD: identity map proved"        $com2 'SVM identity map: PASS'
    Need "AMD: deferred launch armed"      $com2 'SVM: deferred launch ARMED'
    Need "AMD: ExitBootServices handoff"   $com2 'SVM: ExitBootServices handoff'
    # The pin line carries the count the MADT rewrite actually published; the
    # 2-CPU SVM arms (and the two-model arm) advertise 2 of 2 since a9d2568.
    # Assert the line's shape, not a fixed count: the exact number is asserted
    # by the arm-specific pattern below, and "the guest will see 1 CPU" is
    # forbidden for every SVM arm.
    Need "AMD: guest CPU pin line"         $com2 'SVM: guest CPU pin - MADT enabled='
    Need "AMD: launch invariant holds"     $com2 'SVM AP invariant: launch allowed'
    Need "AMD: VMRUN entered the guest"    $com2 'SVM: launch guest.s first #VMEXIT code=0x[0-9A-Fa-f]+'
    Forbid "AMD: no VMX initialisation"    $com2 'initialising VMX'
    Forbid "AMD: no VMLAUNCH"              $com2 'VMLAUNCH'
    Forbid "AMD: no VmxInitialize"         $com2 'VmxInitialize'
} else {
    Need "driver VMX initialisation"    $com2 '\[Sse42Hv\] initialising VMX'
    Need "deferred launch decision"     $com2 '\[Sse42Hv\] launching BSP guest \(VMLAUNCH, deferred\)'
    Need "ExitBootServices bookkeeping" $com2 '\[Sse42Hv\] ExitBootServices: host state is in reserved memory'
}
Forbid "deferred launch failure"    $com2 'deferred launch FAILED'
Forbid "guest self-test failure"    $com2 'GUEST SELF-TEST FAILED'

if ($launcherMode) {
    #
    # The verbose guest self-test runs in VMX non-root and is part of the
    # launcher arm's claim: it is exactly the CPUID.0BH.1 check whose
    # hard-coded EAX == 4 killed the boot on the single-vCPU rig.  The Linux
    # arms use the private rigs' xAPIC profile, where PcdSse42HvVerbose is
    # FALSE because the self-test asserts CPUID.1:ECX[21] (x2APIC), which the
    # xAPIC profile hides.  The S3 rigs are xAPIC too and keep it FALSE.
    #
    Need "verbose guest self-test"  $com2 '\[Sse42Hv\] === GUEST SELF-TEST PASSED'
}

$driverLines = ([regex]::Matches($com2, '(?m)^\[Sse42Hv\]')).Count
if ($driverLines -lt 10) {
    $errors.Add("driver log looks truncated: only $driverLines '[Sse42Hv]' lines")
}

# ---------------------------------------------------------------------------
# Every arm: no crash / panic / fail-stop marker, and no Bochs panic.
# ---------------------------------------------------------------------------
Forbid "launch gate refusal"   $com2 'launch gate: (REFUSING|refusing)'
Forbid "BSP launch failure"    $com2 '\[Sse42Hv\] BSP launch failed'
Forbid "VmxInitialize failure" $com2 'VmxInitialize failed'
Forbid "copy-sync drift"       $com2 'COPY-SYNC: .*drifted'
Forbid "triple fault"          $com2 'GUEST TRIPLE FAULT|triple fault'
Forbid "VM-entry failure"      $com2 'VM-entry failure'
Forbid "FATAL-HALT"            $com2 'FATAL-HALT'
Forbid "bochs panic"           $log  '>>PANIC<<|BX_PANIC|triple fault|VM-entry failure'

if ($launcherMode -or $s3LaunchMode) {
    # -----------------------------------------------------------------------
    # The launcher family: ReadyToBoot hook, EBS handoff, and the post-VMLAUNCH
    # guest workload.  The CPUID vendor values are the driver's own
    # "Sse42HvDxe" signature; a failed VMLAUNCH would return the host CPU's
    # values instead.  The S3 arms suspend instead of finishing the workload.
    # -----------------------------------------------------------------------
    Need "launcher DXE entry"          $com1 'CI-LAUNCHER: DXE driver entry reached'
    Need "launcher RTB armed"          $com1 'CI-LAUNCHER: ReadyToBoot notification armed'
    Need "launcher RTB call"           $com1 'CI-LAUNCHER: ReadyToBoot - calling ExitBootServices'
    Need "launcher EBS returned"       $com1 'CI-LAUNCHER: ExitBootServices returned'
    Need "guest CPUID vendor leaf"     $com1 'guest CPUID\.40000000H eax=0x[0-9A-F]{16} ebx=0x0000000034657353 ecx=0x0000000044764832 edx=0x0000000000006578'
    if ($launcherMode) {
        Need "guest workload finished"     $com1 'CI-LAUNCHER: guest workload done'
    }
} else {
    # -----------------------------------------------------------------------
    # The Linux arms.  COM1 is the guest console; the loader is
    # harness/SelfTest, the kernel is the pinned CI guest, and the last line
    # is the guest init's own completion marker.
    # -----------------------------------------------------------------------
    Need "loader entry"                $com1 '\[SELFTEST\] entry'
    Need "loader container"            $com1 '\[SELFTEST\] container: hv=0x0+ kernel=0x[0-9A-Fa-f]+ initrd=0x[0-9A-Fa-f]+'
    Need "loader kernel scheduled"     $com1 '\[SELFTEST\] kernel boot scheduled at ReadyToBoot'
    Need "loader payload"              $com1 '\[SELFTEST\] (container: hv=0x0+|payload is an ELF64 vmlinux)'
    Need "loader vmlinux entry"        $com1 '\[SELFTEST\] vmlinux: entry=0x[0-9A-Fa-f]+'
    Need "loader published the initrd" $com1 '\[SELFTEST\] initrd: image=0x[0-9A-Fa-fx]+ size=0x[0-9A-Fa-fx]+'
    Need "loader set type_of_loader"   $com1 '\[SELFTEST\] boot_params=0x[0-9A-Fa-f]+ hdr\.version=0x[0-9A-Fa-f]+ hdr\.type_of_loader=0x0*ff'
    Need "loader kernel jump"          $com1 '\[SELFTEST\] vmlinux: boot_params ready, jumping to the kernel entry'
    Need "kernel version"              $com1 'Linux version 6\.10\.14'
    # The kernel's own log, not the loader's: reserve_initrd() only prints this
    # line after it has accepted boot_params.hdr.ramdisk_image/size, so it is
    # the proof that type_of_loader made the handoff real.  Without it the
    # kernel boots and then panics 3 s later on VFS.
    Need "kernel accepted the initrd"  $com1 'RAMDISK: \[mem 0x'
    Need "kernel ran init"             $com1 'Run /init as init process'
    Need "guest banner"                $com1Guest 'GUEST: entry build='
    Need "guest kernel version"        $com1Guest 'GUEST: kver=Linux version 6\.10\.14'
    Need "guest processor count"       $com1Guest ('GUEST: cpuinfo processors=' + $guestCpus)
    Need "guest online set"            $com1Guest 'GUEST: online=\[0-1\]'
    Need "guest completion marker"     $com1Guest 'GUEST: DONE'

    Forbid "kernel panic"              $com1 'Kernel panic'
    Forbid "kernel without a root fs"  $com1 'VFS: Cannot open root device|No filesystem could mount root'
    Forbid "guest SMP failure"         $com1Guest 'GUEST: SMP-FAIL'
    Forbid "guest CPU1 failure"        $com1Guest 'CPU1 failed to report alive state'
    Forbid "kernel BUG"                $com1 'BUG: unable to handle'

    # The guest's own SMP verdict is required for every Linux arm.
    Need "guest SMP pass marker"       $com1Guest 'GUEST: SMP-OK'
    Need "kernel SMP count"            $com1 'smp: Brought up 1 node, 2 CPUs'
    Forbid "kernel counted one CPU"    $com1 'smp: Brought up 1 node, 1 CPU'
    if ($svmMode) {
        #
        # The AMD arms must show the OS *itself* starting its AP under SVM, not
        # a pinned one-CPU guest: the launch advertises both pre-staged CPUs and
        # the AP's intercepted SIPI starts it as a VMRUN guest.
        #
        Need "SVM advertised both CPUs"  $com2 'SVM: guest CPU pin - MADT enabled=2 of 2 virtualized CPU'
        Forbid "SVM pinned the guest to one CPU" $com2 'the guest will see 1 CPU'
        Need "SVM AP was parked"         $com2 '\[AP-PARKED\]'
        #
        # The AP's own markers are written from another CPU into a UART this
        # CPU's DEBUG stream also uses, so they can arrive interleaved; the same
        # facts are reported by the sender's own exit path
        # (SvmApIcrReportStart) and that is the line asserted here.
        #
        # The sender's report prints one field per line (SvmApSerialHexHost),
        # so the pattern spans lines: [AP-START] cpu= ... csbase= ... starts=
        # within a bounded window.  Measured on run 49076427785, rig/amd/
        # com2.out: "[AP-START] cpu=0x00000001 / vv=0x00000097 /
        # csbase=0x00097000 / starts=0x00000001".
        Need "SVM AP started at the guest vector"     $com2 '\[AP-START\][\s\S]{0,200}csbase=0x[\s\S]{0,200}starts=0x'
    }

    if ($Mode -eq "linux-2cpu") {
        # -------------------------------------------------------------------
        # The screen (docs/CI.md, "The guest's screen").  This arm runs the rig
        # with --pci-vga, so the firmware has a GOP, the loader publishes a
        # VESA linear framebuffer in boot_params.screen_info and fbcon paints
        # console=tty0 into it; BX_VGA_RGB captures that framebuffer.  Both
        # halves are asserted, because the failure modes are different and both
        # were measured here:
        #   * no GOP  -> the kernel prints "Console: colour dummy device 80x25",
        #                never opens fb0, and the capture is a blank screen;
        #   * GOP but a stale capture geometry -> the PNG is some other memory
        #                range than the screen, which must be a named failure
        #                rather than a plausible-looking file.
        # The loader's own line is the authority for what the kernel was told;
        # run-rig.sh records the geometry it handed Bochs in vga-geom.txt.
        # -------------------------------------------------------------------
        Need "loader published a VESA LFB" $com1 '\[SELFTEST\] screen_info: VESA LFB \d+x\d+x32 lfb=0x[0-9A-Fa-f]+ pitch=\d+'
        Need "kernel VESA frame buffer"    $com1 'fb0: VESA VGA frame buffer device'
        Need "kernel framebuffer console"  $com1 'Console: switching to colour frame buffer device'
        # NOT forbidden: "Console: colour dummy device 80x25".  That line is
        # printed while console_init() registers the dummy console, *before*
        # fbcon attaches to fb0 - measured in every run that reaches fbcon:
        #   [2.287] Console: colour dummy device 80x25
        #   [3.793] Console: switching to colour frame buffer device 160x50
        # Forbidding it would fail the arm on the normal boot path.
        #
        # The ACPI host-bridge window (Bochs patch 0015) must describe the
        # aperture OVMF used for this RAM size, and the guest must then leave
        # the firmware's VGA BAR where boot_params.screen_info points.  This is
        # the condition the framebuffer capture depends on: when it failed (run
        # 48311132498) Linux said "BAR 0 ... can't claim; no compatible bridge
        # window" and then re-assigned it to 0xC0000000, and vesafb kept writing
        # 0x80000000, which decoded nothing.  These are named failures, not a
        # silent black PNG.
        Need "ACPI PCI window for this RAM size" $log 'ACPI: DSDT PCI0 _CRS 32-bit window 0x80000000-0xFEBFFFFF'
        Forbid "kernel re-assigned the VGA BAR" $com1 'pci 0000:00:02\.0: BAR 0 \[mem 0x[0-9A-Fa-f]+-0x[0-9A-Fa-f]+ pref\]: assigned'
        Forbid "kernel could not claim the VGA BAR" $com1 'pci 0000:00:02\.0: BAR 0 .*can.t claim; no compatible bridge window'
        Forbid "VGA adapter window moved from screen_info" $log 'Memory access handlers unregistered: 0x0*80000000'

        $geomPath = Join-Path $resultDir "vga-geom.txt"
        $screenMatch = [regex]::Match($com1,
            '\[SELFTEST\] screen_info: VESA LFB (\d+)x(\d+)x(\d+) lfb=0x([0-9A-Fa-f]+) pitch=(\d+)')
        if (-not [System.IO.File]::Exists($geomPath)) {
            $errors.Add("capture geometry: vga-geom.txt missing - the framebuffer capture is unproven")
        } elseif (-not $screenMatch.Success) {
            $errors.Add("capture geometry: no 'screen_info: VESA LFB' line to compare with the capture")
        } else {
            $geomText = [System.IO.File]::ReadAllText($geomPath)
            $gm = [regex]::Match($geomText, 'vga-geom=(\d+)x(\d+)x(\d+),0x([0-9A-Fa-f]+)')
            if (-not $gm.Success) {
                $errors.Add("capture geometry: vga-geom.txt unreadable ($($geomText.Trim()))")
            } else {
                $gw = $gm.Groups[1].Value
                $gh = $gm.Groups[2].Value
                $gb = $gm.Groups[3].Value
                # SerialHex prints 16 zero-padded lowercase digits; the geometry
                # file carries the same value without padding.  Normalise both
                # to "no leading zeros, lowercase" and compare as text.
                $glfb = ($gm.Groups[4].Value -replace '^0+', '').ToLower()
                $sw = $screenMatch.Groups[1].Value
                $sh = $screenMatch.Groups[2].Value
                $sb = $screenMatch.Groups[3].Value
                $slfb = ($screenMatch.Groups[4].Value -replace '^0+', '').ToLower()
                $spitch = [int]$screenMatch.Groups[5].Value
                if (($gw -ne $sw) -or ($gh -ne $sh) -or ($gb -ne $sb) -or ($glfb -ne $slfb)) {
                    $errors.Add("capture geometry MISMATCH: BX_VGA_GEOM=$($gw)x$($gh)x$($gb),0x$($glfb) but the loader published $($sw)x$($sh)x$($sb),0x$($slfb) - the PNG would not be this boot's screen")
                }
                if ($spitch -ne ([int]$sw * 4)) {
                    $errors.Add("capture geometry: screen_info pitch=$spitch is not $sw*4; BX_VGA_RGB reads w*4 bytes per row")
                }
            }
        }
    }

    if ($Mode -in @("linux-x2apic", "linux-x2apic-s3")) {
        Need "x2APIC MADT rewrite armed" $com2 'MADT-REWRITE: ARMED profile=x2apic'
        Need "x2APIC kernel evidence"    $com1 '(?i)x2apic: enabled by BIOS'
        Need "guest APIC table"          $com1Guest 'GUEST: madt type9=2 type0=0'
        Need "guest x2APIC pass marker"  $com1Guest 'GUEST: X2APIC-OK'
        Forbid "guest x2APIC absent"     $com1Guest 'GUEST: X2APIC-ABSENT'
    }

    if ($Mode -in @("linux-s3", "linux-x2apic-s3")) {
        Need "S3 armed in the driver"     $com2 'S3 ARMED: dispatch hook'
        Need "guest selected deep sleep"  $com1Guest 'GUEST: mem_sleep now = \[.*\[deep\]\]'
        #
        # Three suspend/resume cycles (S3_CYCLES in hw/ci/guest/init.c).  The
        # guest prints one requested/resumed/cpu1-online triple per cycle and a
        # final S3-CYCLES-OK; every driver milestone below is required once per
        # cycle, so a hypervisor that only survives the first resume goes red.
        #
        foreach ($c in 1..3) {
            Need "cycle ${c}: guest requested S3"     $com1Guest ("S3INIT: cycle=" + $c + "/3: writing 'mem' to /sys/power/state")
            Need "cycle ${c}: guest resumed"          $com1Guest ("S3INIT: WAKE-OK cycle=" + $c + " \(suspend returned 0x[0-9a-f]+\)")
            Need "cycle ${c}: guest cpu1 back online" $com1Guest ("GUEST: S3-OK cycle=" + $c + " cpu1_online=1")
        }
        Need "three guest cycles reported" $com1Guest 'GUEST: S3-CYCLES-OK cycles=3'
        NeedCount "three S3 entries (AP parked each time)" $com2 'S3 ENTRY: parking 1 AP\(s\)' 3
        NeedCount "three firmware S3 resume dispatches" $com2 'S3 RESUME: boot-script dispatch - re-arming the hypervisor' 3
        NeedCount "three BSP re-launches as guest" $com2 'S3 resume: BSP re-launched into VMX non-root' 3
        NeedCount "three AP re-parks after the reset" $com2 'S3 resume: 1/1 AP\(s\) parked under the hypervisor' 3
        # -------------------------------------------------------------------
        # The PI 16-bit FACS transfer.  This arm is a real Linux guest, whose
        # FACS carries only FIRMWARE_WAKING_VECTOR, so OVMF takes
        # AsmTransferControl: it clears CR0.PE and then runs rdmsr/wrmsr/mov cr4
        # at ring 0 in real mode.  Those must run in the RING-0 real-mode view
        # (not as a CPL-3 VM86 guest, which #GP'd them and skipped 721,800
        # bytes), and the transfer's real-mode far jump must hand over to the
        # VM86 wake guest at the OS's own vector - on every resume.
        # -------------------------------------------------------------------
        # The "16-bit FACS transfer -> RING-0 real-mode view" line is printed on
        # CPU0 while the firmware's relocated AP loop (CPU1) is still printing on
        # the same COM2 UART, and the two DEBUG streams interleave byte-wise.
        # With the entry-time launch's timing the marker was measured garbled on
        # ALL THREE resumes (run 51453736904: the text was cut into CPU1's
        # "firmware loop halted ..." line), so a clean copy of that line cannot
        # be required.  Per-cycle proof of the ring-0 real-mode view comes from
        # the far-jump handover line instead: only VmxWakeRealModeGp prints it,
        # and that handler runs only while WakeRealMode is set, which only
        # VmxEnterWakeReal (the FACS transfer entry) sets.  It is emitted after
        # the AP's output has gone quiet and is required three times below,
        # together with the VM86 wake-guest entry and the ring-0 forward
        # continuation of every cycle.
        NeedCount "three far jumps handed to the wake guest" $com2 'S3 WAKE: ring-0 real-mode transfer: far jmp at rip=0x[0-9A-Fa-f]+ -> [0-9A-Fa-f]{4}:[0-9A-Fa-f]{4}' 3
        NeedCount "three VM86 wake guests entered" $com2 'S3 WAKE: ring-0 real-mode transfer -> VM86 wake guest at [0-9A-Fa-f]{4}:[0-9A-Fa-f]{4} \(linear 0x[0-9A-Fa-f]+\), cr0=0x[0-9A-Fa-f]+ cr3=0x[0-9A-Fa-f]+' 3
        NeedCount "three ring-0/VM86 forward continuations" $com2 'S3 WAKE: forward continuation - CR0\.PE=1 at rip=0x' 3
        NeedCount "three AP park slots re-published" $com2 'S3 park: re-published \d+ AP slot\(s\) after the reset' 3
        Forbid "S3 refused"               $com2 'S3 refused'
        Forbid "S3 wake/re-arm failure"   $com2 'S3 wake/re-arm failed'
        Forbid "S3 sleep did not take"    $com2 'S3 sleep did not take'
        Forbid "S3 not armed"             $com2 'S3 resume support not armed'
        Forbid "transfer refused"         $com2 'S3 WAKE: REFUSED'
        Forbid "runaway #GP skip loop"    $com2 'RUNAWAY SKIP LOOP'
        Forbid "guest S3 failure"         $com1Guest 'GUEST: S3-FAIL'
        Forbid "guest S3INIT failure"     $com1Guest 'S3INIT: FAIL'
    }
}

# ---------------------------------------------------------------------------
# The AMD-V S3 cycle (docs/S3_SVM_AP_RESUME.md section 4).  On SVM the S3
# #VMEXIT is never resumed: the platform is a package reset, so the driver
# publishes a stub, executes the real OUT, the machine restarts at the stub,
# SVM is rebuilt from the reset state (VM_CR / EFER.SVME / VM_HSAVE_PA), every
# AP is re-parked and the guest is VMRUN at its own stashed waking vector.
# ---------------------------------------------------------------------------
if ($Mode -eq "svm-linux-s3") {
    Need "S3 armed in the driver"        $com2 'S3 ARMED|S3-SVM: wake chain prepared'
    # The AMD path parks the AP at the ExitBootServices notification and marks it
    # with the [AP-PARKED] breadcrumb (measured on the local turion64_tyler S3
    # run); the "S3 ENTRY: parking N AP(s)" text is the VT-x S3 launcher's line.
    Need "S3 parked the AP"              $com2 '\[AP-PARKED\]'
    Need "every AP parked before sleep"  $com2 'SVM AP invariant: launch allowed - guest_visible=2'
    Need "one AP was pre-staged"         $com2 'AP\(s\) pre-staged'
    Need "guest selected deep sleep"     $com1Guest 'GUEST: mem_sleep now = \[.*\[deep\]\]'
    #
    # Three suspend/resume cycles (S3_CYCLES in hw/ci/guest/init.c).  The guest
    # prints one requested/resumed/cpu1-online triple per cycle and a final
    # S3-CYCLES-OK; every driver milestone below is required once per cycle, so
    # a hypervisor that only survives the first resume goes red (the FACS
    # restore in the wake C stage and the NMI gate rebuild on every resume are
    # what make the 2nd/3rd cycle work).
    #
    foreach ($c in 1..3) {
        Need "cycle ${c}: guest requested S3"     $com1Guest ("S3INIT: cycle=" + $c + "/3: writing 'mem' to /sys/power/state")
        Need "cycle ${c}: guest resumed"          $com1Guest ("S3INIT: WAKE-OK cycle=" + $c + " \(suspend returned 0x[0-9a-f]+\)")
        Need "cycle ${c}: guest cpu1 back online" $com1Guest ("GUEST: S3-OK cycle=" + $c + " cpu1_online=1")
    }
    Need "three guest cycles reported"   $com1Guest 'GUEST: S3-CYCLES-OK cycles=3'
    NeedCount "three SLP_EN writes trapped and classified" $com2 'S3-SVM: PM1 write port=0x[0-9A-Fa-f]+ size=[0-9]+ value=0x[0-9A-Fa-f]+ .*class=1 armed=1' 3
    NeedCount "three FACS stashes/publishes" $com2 'S3 wake: published stub 0x[0-9A-Fa-f]+ - guest FWV 0x[0-9A-Fa-f]+ stashed' 3
    # The AMD S3 exit is not resumed: the handler writes the real OUT and the
    # platform restarts at the published stub.  "S3 WAKE: stage 3 (C) entered"
    # is the measured proof that the OUT reached the chipset, and the bochs.log
    # "cpu reset: S3 resume, waking vector" assertion below is the model's half.
    NeedCount "three real sleep OUTs reached the chipset" $com2 'S3 WAKE: stage 3 \(C\) entered' 3
    NeedCount "three platform resets at the stub" $log 'cpu reset: S3 resume, waking vector 0x' 3
    NeedCount "three post-reset entries" $com2 'S3-SVM: post-reset entry' 3
    NeedCount "three VM_CR reads after the reset" $com2 'S3-SVM: VM_CR=0x[0-9A-Fa-f]+ SVMDIS=[01] LOCK=[01]' 3
    NeedCount "three SVM re-enables from reset" $com2 'S3-SVM: SVM re-enabled from the reset state' 3
    NeedCount "three VM_HSAVE_PA verifications" $com2 'S3-SVM: SVM re-enabled from the reset state.*VM_HSAVE_PA=0x' 3
    NeedCount "three VV cache invalidations" $com2 'S3-SVM: VV capture cache invalidated' 3
    NeedCount "three AP re-parks" $com2 'S3-SVM: AP re-park: 1/1 AP\(s\) back under SVM after the reset' 3
    NeedCount "three invariant holds after resume" $com2 'S3-SVM: invariant holds - guest_visible_cpus=2' 3
    NeedCount "three guest VMRUN entries at the stashed vector" $com2 'S3-SVM: VMRUN -> guest at CS:IP [0-9A-Fa-f]{4}:[0-9A-Fa-f]{4} \(linear 0x[0-9A-Fa-f]+\), real mode' 3
    Forbid "S3 refused"                  $com2 'S3-SVM: REFUSED|S3-SVM: nothing serviceable'
    Forbid "S3 fail-closed"              $com2 'S3-SVM: FATAL'
    Forbid "S3 did not suspend"          $com2 'S3-SVM: the platform did not suspend'
    Forbid "S3 wake chain refused"       $com2 'S3-SVM: the wake chain refused'
    Forbid "guest S3 failure"            $com1Guest 'GUEST: S3-FAIL'
    Forbid "guest S3INIT failure"        $com1Guest 'S3INIT: FAIL'
}

# ---------------------------------------------------------------------------
# The VT-x S3 cycle (both resume mechanisms).  These are the milestones the
# AMD-V proof established (docs/S3_SVM_AP_RESUME.md section 4), asserted here on
# the Intel backend: guest publishes its own FACS waking vector and writes
# SLP_TYP=S3|SLP_EN; the policy traps it and stashes/overwrites both FACS
# fields; every AP is parked; the real OUT is executed and the exit is NOT
# resumed; the platform resets; the wake chain rebuilds VMX, re-parks the APs
# and ENTERS the guest at its own vector; the guest runs under the hypervisor
# and idles in HLT.
# ---------------------------------------------------------------------------
if ($s3LaunchMode) {
    Need "S3 armed for this boot"        $com2 'S3 ARMED'
    Need "guest published its vector"    $com1 'CI-LAUNCHER: S3 test - FACS\+0x0C=0x0x[0-9A-Fa-f]+ FACS\+0x18=0x0x'
    Need "guest requested S3"            $com1 'CI-LAUNCHER: S3 test - writing SLP_TYP=S3\|SLP_EN'
    Need "first SLP_EN classified as S3" $com2 'S3 IO: OUT 0xB004 <- 0x2401 .*armed=1 .*class=1'
    #
    # Three suspend/resume cycles: the launcher requests the first S3; the
    # resume blob then re-requests the 2nd and 3rd from itself (page limit 3)
    # and prints its per-wake R/V/M marker three times, followed by the final
    # S3-CYCLES-DONE.  Every teardown/wake milestone is required once per cycle.
    #
    NeedCount "three guest entries at the vector (R/V/M per wake)" $com1 'RV346573534476483200006578M334E4753' 3
    Need "three cycles completed"        $com1 'S3-CYCLES-DONE'
    NeedCount "three AP parks before teardown" $com2 'S3 ENTRY: parking 1 AP\(s\)' 3
    NeedCount "three times every AP reported parked" $com2 'S3 entry: 1/1 AP\(s\) parked' 3
    NeedCount "three real sleep OUTs issued" $com2 'S3 entry: BSP VMX off, issuing real sleep OUT 0x2401' 3
    NeedCount "three platform S3 suspends" $log 'ACPI control: suspend to ram' 3
    # The PI arm's blob HLTs in 32-bit protected mode, which is a normal HLT
    # exit with no dedicated INFO line in a shipped debug mask; the legacy arm
    # (below) has an explicit VM86 HLT idle line to assert.
    Forbid "SLP_EN write resumed"        $com2 'S3 ENTRY: wake chain refused|S3 entry: platform did not suspend'
    Forbid "S3 re-arm failure"           $com2 'S3-REARM-FAIL|S3 wake/re-arm failed'
    Forbid "guest triple fault"          $com2 'GUEST TRIPLE FAULT'

    if ($Mode -eq "vtx-s3-legacy") {
        # -------------------------------------------------------------------
        # The production branch on the target board: the firmware has no PI S3
        # stack, so the driver owns the FACS waking vector.  The rig forces the
        # branch with the default-FALSE PCD; the firmware's own S3 modules stay
        # in place because removing S3SaveStateDxe breaks QemuFwCfgS3Dxe.
        # Three cycles: after each wake the C stage restores the FACS to the
        # guest's vectors, so the next publish reads the guest vector again; the
        # 2nd/3rd S3 writes come from the VM86 wake guest and are routed to the
        # armed teardown (the 1st came through the launcher's I/O exit).
        # -------------------------------------------------------------------
        Need "wake-chain branch taken"      $com2 'rig-forced wake chain|no EFI_S3_SAVE_STATE_PROTOCOL'
        NeedCount "three guest vectors read from FACS" $com2 'S3 wake: FACS=0x[0-9A-Fa-f]+ len=0x[0-9A-Fa-f]+ ver=[0-9]+ guest FWV=0x[0-9A-Fa-f]+' 3
        NeedCount "three FACS field stash/publish runs" $com2 'published stub 0x[0-9A-Fa-f]+ - guest FWV 0x[0-9A-Fa-f]+ stashed' 3
        NeedCount "three stub breadcrumb runs (AMG4PEC3LK)" $com1 'AMG4PEC3LK' 3
        NeedCount "three stage-3 wake entries" $com2 'S3 WAKE: stage 3 \(C\) entered' 3
        NeedCount "three FACS guest-vector restores" $com2 'S3 WAKE: FACS 0x[0-9A-Fa-f]+ restored to the guest' 3
        NeedCount "three VMX rebuilds after the reset" $com2 'S3 WAKE: block: vmxon=0x[0-9A-Fa-f]+ vmcs=0x[0-9A-Fa-f]+' 3
        NeedCount "three AP re-parks after the reset" $com2 'S3 WAKE: 1/1 AP\(s\) parked under the hypervisor' 3
        NeedCount "three VM86 wake-guest launches" $com2 'S3 WAKE: VMLAUNCH -> VM86 guest at CS:IP = [0-9A-Fa-f]{4}:0000 \(linear 0x[0-9A-Fa-f]+\), the OS.s own wake vector' 3
        NeedCount "three Bochs S3 resumes at the stub" $log 'cpu reset: S3 resume, waking vector 0x' 3
        Need "HLT idle in the VM86 guest"   $com2 'S3 WAKE: HLT idle at rip=0x[0-9A-Fa-f]+'
        NeedCount "two wake-guest S3 writes routed to the armed teardown" $com2 'VM86 wake guest: S3 OUT 0x2401' 2
        # The S3 wake guest's idle HLT must be EMULATED, not skipped: the old
        # skip policy produced 46,000+ '#GP at rip=0x52' sites in one wake.
        Forbid "VM86 HLT skip flood"        $com2 'VM86: unhandled #GP|VM86: still skipping #GP'
    }

    if ($Mode -eq "vtx-s3-pi") {
        # -------------------------------------------------------------------
        # The PI boot-script branch: OVMF's S3 resume replays the script, calls
        # the registered DISPATCH entry (S3VmxReArm), which rebuilds VMX,
        # re-parks the APs and re-launches the BSP as a guest; OVMF then
        # transfers to the guest's own FACS vector (32-bit form, paging off).
        # Three cycles: the blob's 2nd/3rd PM1a writes are normal I/O exits on
        # the re-launched BSP VMCS and take the same armed teardown as the first.
        # -------------------------------------------------------------------
        Need "PI dispatch registered"       $com2 'S3: PI dispatch hook registered'
        NeedCount "three boot-script dispatch runs" $com1 'BootScriptExecuteDispatch' 3
        NeedCount "three S3VmxReArm runs"   $com2 'S3 RESUME: boot-script dispatch - re-arming the hypervisor' 3
        NeedCount "three AP re-parks after the reset" $com2 'S3 resume: 1/1 AP\(s\) parked under the hypervisor' 3
        NeedCount "three BSP re-launches as a guest" $com2 'S3 resume: BSP re-launched into VMX non-root' 3
        NeedCount "three trapped SLP_EN S3 writes" $com2 'S3 IO: OUT 0xB004 <- 0x2401 .*armed=1 .*class=1' 3
        NeedCount "three firmware transfers to the OS" $com1 'Transfer to 32bit OS waking vector - [0-9A-Fa-f]+' 3
        Need "Bochs cold-reset S3 path"     $log  'ACPI: no firmware waking vector reported'
        Forbid "PI path used the FACS hook" $com2 'S3 IO: .*chain=1|S3 wake: published stub'
    }
}

# ---------------------------------------------------------------------------
# Publishable evidence: the key driver/loader/guest lines and the run status,
# written to a file that the always-run annotation step reads.  The append-only
# error list is written unconditionally (empty means the assertion passed).
# ---------------------------------------------------------------------------
$statusPath = Join-Path $resultDir "run-status.txt"
$statusText = if ([System.IO.File]::Exists($statusPath)) {
    [System.IO.File]::ReadAllText($statusPath).Replace("`r", " ").Replace("`n", " ")
} else {
    "no run-status.txt"
}
$key2 = @($com2 -split "`n" | Where-Object {
    $_ -match '\[KAT\] === Summary|\[Sse42Hv\] (detected |initialising VMX|launching BSP|ExitBootServices:|S3 )'
} | Select-Object -Last 12) -join " | "
$key1 = @($com1 -split "`n" | Where-Object {
    $_ -match 'CI-LAUNCHER: (DXE|ReadyToBoot|ExitBootServices|guest CPUID|guest workload)|SELFTEST\]|Linux version|smp: Brought|GUEST:|S3INIT:'
} | Select-Object -Last 12) -join " | "
$katLabel = if ($svmMode) { "n/a" } else { "$katTotal/0" }
$evidenceText = ("mode=" + $Mode + " KAT=" + $katLabel + " floor=" + $floor +
    " driverlines=" + $driverLines + " status=[" + $statusText + "]`nCOM2=[" +
    $key2 + "]`nCOM1=[" + $key1 + "]")
[System.IO.File]::WriteAllText($evidencePath, $evidenceText)
[System.IO.File]::WriteAllText($errorsPath, ($errors -join "`n"))

Write-Output "assert mode          : $Mode (expected $expectedCpus vCPU)"
Write-Output "KAT total reported   : $katLabel (floor from source: $floor)"
Write-Output "driver lines (COM2)  : $driverLines"
Write-Output "driver log bytes     : $($com2.Length)"
Write-Output "guest/launcher bytes : $($com1.Length)"
Write-Output "bochs log bytes      : $($log.Length)"

if ($errors.Count -gt 0) {
    Write-Output ""
    Write-Output "RIG ASSERTION: FAILED"
    foreach ($e in $errors) { Write-Output "  $e" }

    # Workflow annotations are the only diagnostics readable without the
    # runner's log (the repository is public, the Actions log API is not), so
    # a red run must name its stop point in the annotations.  One annotation
    # per failed marker plus one evidence line with both serial tails.
    foreach ($e in $errors) {
        $flat = (($e -replace "`r", " ") -replace "`n", " ")
        Write-Output ("::error title=RIG ASSERTION (" + $Mode + ")::" + $flat)
    }

    $tail1 = @($com1 -split "`n" | Select-Object -Last 4) -join " | "
    $tail2 = @($com2 -split "`n" | Select-Object -Last 4) -join " | "
    $flat1 = ((($tail1 -replace "`r", " ") -replace "`n", " ")).Trim()
    $flat2 = ((($tail2 -replace "`r", " ") -replace "`n", " ")).Trim()
    if ($flat1.Length -gt 600) { $flat1 = $flat1.Substring($flat1.Length - 600) }
    if ($flat2.Length -gt 600) { $flat2 = $flat2.Substring($flat2.Length - 600) }
    Write-Output ("::error title=RIG EVIDENCE (" + $Mode + ")::KAT=" + $katTotal +
        " floor=" + $floor + " COM1=[" + $flat1 + "] COM2=[" + $flat2 + "]")
    exit 1
}

$claim = if ($Mode -eq "launcher") {
    "KAT $katTotal/0, driver entry path, deferred VMLAUNCH, guest CPUID under VMX, no crash markers"
} elseif ($Mode -eq "linux-2cpu") {
    "KAT $katTotal/0, Linux 6.10 guest booted under VMX from the loader's initramfs (kernel accepted boot_params, RAMDISK, Run /init), 2 CPUs online, framebuffer console on the VESA LFB, no crash markers"
} elseif ($Mode -eq "linux-x2apic") {
    "KAT $katTotal/0, Linux 6.10 guest under VMX on the x2APIC platform profile (kernel uses x2APIC, MADT type-9 only), 2 CPUs online, no crash markers"
} elseif ($Mode -eq "linux-x2apic-s3") {
    "KAT $katTotal/0, Linux 6.10 guest on the x2APIC platform profile through THREE ACPI S3 suspend/resume cycles (kernel uses x2APIC, MADT type-9 only, PI 16-bit wake transfer, AP back online each cycle)"
} elseif ($Mode -eq "svm-linux") {
    "KAT n/a (the VT-x machine-model battery is not run on the AMD path), Linux 6.10.14 booted on the AMD-V backend (turion64_tyler): SVM installed, identity map proved, VMRUN at ExitBootServices, the guest's MADT advertises both virtualized CPUs, the OS's own INIT-SIPI-SIPI is intercepted and each AP is started as a VMRUN guest at the OS's vector, kernel accepted boot_params, /init ran and both CPUs are online, no crash markers"
} elseif ($Mode -eq "svm-linux-s3") {
    "KAT n/a (the VT-x machine-model battery is not run on the AMD path), AMD-V 2-vCPU S3 through the FACS wake chain, THREE suspend/resume cycles: per cycle SLP_EN trapped and not resumed, both FACS fields stashed/patched, real OUT, package reset, VM_CR/EFER.SVME/VM_HSAVE_PA rebuilt, APs re-parked, guest VMRUN at its own stashed vector and resumed with cpu1 back online; every per-cycle driver milestone and guest WAKE-OK/S3-OK line is required three times"
} elseif ($Mode -eq "vtx-s3-legacy") {
    "KAT $katTotal/0, VT-x 2-vCPU S3 through the LEGACY FACS wake chain, THREE suspend/resume cycles: per cycle SLP_EN trapped and not resumed (1st via the launcher I/O exit, 2nd/3rd from the VM86 wake guest), both FACS fields stashed/patched and restored to the guest after each wake, 1/1 AP parked, platform reset, stub rebuilt VMX, AP re-parked, guest entered at its own vector in VM86; the guest's R/V/M marker is required three times and S3-CYCLES-DONE once"
} elseif ($Mode -eq "vtx-s3-pi") {
    "KAT $katTotal/0, VT-x 2-vCPU S3 through the PI boot-script dispatch, THREE suspend/resume cycles: per cycle SLP_EN trapped and not resumed, 1/1 AP parked, platform reset, OVMF replayed the script and called S3VmxReArm, VMX rebuilt, AP re-parked, BSP re-launched, firmware transferred to the guest's own FACS vector under VMX; the guest's R/V/M marker is required three times and S3-CYCLES-DONE once"
} else {
    "KAT $katTotal/0, Linux 6.10 guest, 2-vCPU ACPI S3 suspend/resume through the Bochs wake-vector patch, THREE suspend/resume cycles: per cycle the PI 16-bit FACS transfer, ring-0 real-mode view, VM86 wake guest, AP re-park and BSP re-launch are required, and the guest reports WAKE-OK/S3-OK with cpu1 back online each time, no crash markers"
}

# Public notice with the measured values.  This is the evidence record that
# survives without the runner log (the repository is public and the
# check-run annotations API is readable); it also prints the KAT total the
# task asks for.
$evidence = @()
if ($linuxMode) {
    foreach ($pattern in @(
        'smp: Brought up 1 node, \d+ CPUs',
        'GUEST: entry build=\S+',
        'GUEST: dmesg-x2apic=[^\r\n]*',
        'GUEST: madt type9=\d+ type0=\d+',
        'GUEST: SMP-OK',
        'GUEST: X2APIC-OK',
        'S3INIT: WAKE-OK[^\r\n]*',
        'GUEST: S3-OK[^\r\n]*',
        'GUEST: S3-CYCLES-OK[^\r\n]*')) {
        $m = [regex]::Match($com1, $pattern)
        if ($m.Success) { $evidence += $m.Value }
    }
    $runInit = [regex]::Match($com1, 'Run /init as init process')
    if ($runInit.Success) { $evidence += $runInit.Value }
    $fbcon = [regex]::Match($com1, 'Console: switching to colour frame buffer device[^\r\n]*')
    if ($fbcon.Success) { $evidence += $fbcon.Value }
    $rd = [regex]::Match($com1, 'RAMDISK: \[mem[^\r\n]*')
    if ($rd.Success) { $evidence += $rd.Value }
}
if ($s3LaunchMode) {
    foreach ($pattern in @(
        'S3 IO: OUT 0xB004 <- 0x2401[^\r\n]*',
        'VM86 wake guest: S3 OUT[^\r\n]*',
        'S3 wake: published stub[^\r\n]*',
        'S3 WAKE: FACS 0x[0-9A-Fa-f]+ restored[^\r\n]*',
        'S3 entry: 1/1 AP\(s\) parked[^\r\n]*',
        'S3 WAKE: stage 3 \(C\) entered[^\r\n]*',
        'S3 WAKE: 1/1 AP\(s\) parked under the hypervisor[^\r\n]*',
        'S3 WAKE: VMLAUNCH -> VM86 guest[^\r\n]*',
        'S3 WAKE: HLT idle[^\r\n]*',
        'S3 resume: 1/1 AP\(s\) parked under the hypervisor[^\r\n]*',
        'S3 resume: BSP re-launched into VMX non-root[^\r\n]*',
        'Transfer to 32bit OS waking vector[^\r\n]*')) {
        $m = [regex]::Match($com2 + "`n" + $com1, $pattern)
        if ($m.Success) { $evidence += $m.Value }
    }
    $blobCount = [regex]::Matches($com1, 'RV346573534476483200006578M334E4753').Count
    if ($blobCount -gt 0) { $evidence += ("guest resume blob R/V/M x" + $blobCount) }
    $done = [regex]::Match($com1, 'S3-CYCLES-DONE')
    if ($done.Success) { $evidence += "guest cycles complete: S3-CYCLES-DONE" }
}
if ($Mode -eq "svm-linux-s3") {
    foreach ($pattern in @(
        'S3-SVM: PM1 write[^\r\n]*',
        'S3 wake: published stub[^\r\n]*',
        'S3-SVM: post-reset entry[^\r\n]*',
        'S3-SVM: SVM re-enabled from the reset state[^\r\n]*',
        'S3-SVM: VMRUN -> guest at CS:IP[^\r\n]*',
        'S3INIT: WAKE-OK[^\r\n]*',
        'GUEST: S3-OK[^\r\n]*',
        'GUEST: S3-CYCLES-OK[^\r\n]*')) {
        $m = [regex]::Match($com2 + "`n" + $com1, $pattern)
        if ($m.Success) { $evidence += $m.Value }
    }
}
$notice = ("KAT " + $katLabel + " " + (($evidence | ForEach-Object { "| " + $_ }) -join " "))
Write-Output ("::notice title=RIG PASS (" + $Mode + ")::" + $notice)

Write-Output ""
Write-Output "RIG ASSERTION: PASS - $claim"
exit 0
