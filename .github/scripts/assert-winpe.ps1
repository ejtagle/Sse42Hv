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
#   stage 4 console   WinPE user mode is on the screen AND has written a marker
#                     to the boot disk it was started from.
#   stage 5 s3 ladder the guest's own virtio-gpu S3 ladder ran its three
#                     suspend/resume cycles and its journal, read back out of
#                     winpe.img, records the `powercfg /a` probe, a pre-sleep
#                     marker and a sleep return of 0 for cycles 1, 2 and 3, and
#                     the ladder-done marker.
#
# Stage 4 is two independent observations, because the two channels this arm
# used before were both blind:
#
#   * the *screen* is read from the VBE linear framebuffer at its real PCI BAR
#     base (BX_VGA_GEOM="1280x800x32,0xC0000000").  The old rig passed ",0" and
#     the capture then read guest physical 0 - the IVT - so every "frame" was
#     noise and never an observation of the guest.  The signature is the WinPE
#     desktop colour with a large console window on it and console text rows
#     inside that window; a black boot screen, the Windows Boot Manager or the
#     firmware splash do not have it (see -Framebuffer).
#   * the *marker* is written by the guest's own startnet.cmd to the FAT32
#     volume the firmware booted from, with a per-run prefix and cmd's %RANDOM%
#     suffix.  The host reads the bytes back out of the disk image.  This is a
#     device that really exists in this guest (the ATA disk), unlike the old
#     COM2 channel: WinPE has no COM2 device, so "no marker on COM2" never
#     meant anything.
#
# The gate is all four boot stages when the workflow passes -RequireLoader
# -RequireConsole, plus the S3 ladder stage when it passes -S3Journal ...
# -RequireS3.  The two REQUIRED WinPE S3 cells (VT-x and AMD-V) pass all of
# them.  A stage that is not observed is reported as "not reached" and fails if
# it was required; nothing here is claimed unless it is in the capture.
#
#   powershell -File .github\scripts\assert-winpe.ps1 `
#       -Com1 out\winpe\com1.out -Com2 out\winpe\com2.out `
#       -BochsLog out\winpe\bochs.log -KatAudit out\winpe\kat-audit.txt `
#       -Framebuffer out\winpe\console.rgb -Png out\winpe\console.png `
#       -DiskImage out\winpe\winpe.img -MarkerPrefix WINPE-CONSOLE-REACHED-123 `
#       -ExpectedCpus 1 -RequireLoader -RequireConsole
#
# The AMD-V (SVM) 2-CPU WinPE S3 cell passes -SvmMode.  The SVM backend has
# no VMCS, no VMLAUNCH and no KAT battery, so stage 1's VT-x lines are not
# evidence of a correct AMD boot; the positive proof is the SVM install, the
# identity-map test, the deferred-launch arm, the ExitBootServices handoff and
# the AP park markers, mirroring assert-rig.ps1's svm-linux mode.  The CPU
# count is asserted through the driver's "detected N logical CPU(s)" line and
# the guest's own NPROC marker line, never through the VT-x-only lines.
#
# The S3 ladder evidence is the guest's OWN journal, read back out of
# winpe.img by the boot step and passed as -S3Journal: -RequireS3 makes the
# nine markers in it (three suspend/resume cycles) a required stage 5 (the
# WinPE S3 cells pass it).

param(
    [Parameter(Mandatory = $true)][string]$Com1,
    [Parameter(Mandatory = $true)][string]$Com2,
    [Parameter(Mandatory = $true)][string]$BochsLog,
    [string]$KatAudit = "",
    [int]$ExpectedCpus = 0,
    [switch]$RequireLoader,
    [switch]$RequireConsole,
    [int]$BudgetSeconds = 0,
    # The corrected framebuffer capture (VBE LFB at its real base) and its PNG.
    [string]$Framebuffer = "",
    [string]$Png = "",
    [string]$ScreenGeom = "1280x800x32",
    # The guest-written marker: prefix plus cmd's two %RANDOM% suffixes.
    [string]$DiskImage = "",
    [string]$MarkerPrefix = "",
    # The AMD-V (SVM) 2-CPU WinPE S3 cell: the backend has no KAT battery and
    # no VMX lines, so the VT-x stage-1 evidence is replaced by the SVM
    # install/handoff/AP evidence (see assert-rig.ps1's svm-linux mode).
    [switch]$SvmMode,
    # The guest's own S3 ladder journal (vgpu-s3-journal.txt, read back out of
    # winpe.img by the boot step).  -RequireS3 makes its nine guest markers
    # (three suspend/resume cycles) a required stage 5; the WinPE S3 cells
    # pass -S3Journal and -RequireS3.
    [string]$S3Journal = "",
    [switch]$RequireS3
)

$ErrorActionPreference = "Stop"

# Any exception is a red arm with a reason on the wire, never a bare crash:
# write the detail next to the captures (the artifact step uploads it).
trap {
    $detail = "assert-winpe.ps1 EXCEPTION: " + $_.Exception.GetType().Name + ": " +
        $_.Exception.Message + " at line " + $_.InvocationInfo.ScriptLineNumber +
        ": " + (($_.InvocationInfo.Line -replace "\s+", " ").Trim())
    try {
        $dir = [System.IO.Path]::GetDirectoryName($Com2)
        if ([string]::IsNullOrEmpty($dir)) { $dir = "." }
        [System.IO.File]::WriteAllText((Join-Path $dir "assertion-errors.txt"), $detail)
    } catch {
    }
    Write-Output $detail
    Write-Output "WINPE ASSERTION: FAILED"
    exit 1
}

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
#
# The KAT battery and the VMX lines are VT-x-only: the SVM backend returns
# from the CPU gate before the KAT (hw/platform/DxeMain.c, "entry: AMD-V (SVM)
# backend installed - returning before the VT-x machine model"), so on an AMD
# boot they are absent by design and the SVM evidence below replaces them.
# ---------------------------------------------------------------------------
$katMatch = [regex]::Match($com2, '\[KAT\] === Summary: (\d+) passed, (\d+) failed ===')
$katTotal = 0
if (-not $SvmMode) {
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
    if ($katMatch.Success -and $katTotal -lt $floor) {
        $errors.Add("KAT SHORT: run reported $katTotal passes, the source has $floor KAT_PASS call sites")
    }
    $katOk = $katMatch.Success -and ($katMatch.Groups[2].Value -eq '0') -and ($katTotal -ge $floor)
} else {
    # SVM mode: no KAT battery runs, so nothing is asserted about it; the
    # presence of a KAT summary would mean the VT-x path ran on an AMD part.
    $katOk  = $true
    $floor  = 0
}

# The driver's "detected N logical CPU(s)" line is the VT-x-path CPU-count
# evidence; on the SVM path it is printed only after a CLEAN gate pass
# (hw/platform/DxeMain.c, the gSse42HvBackend == Svm block).  In SVM mode a
# gate refusal skips it, so it is not a hard requirement here - the SVM
# CPU-count proof is the guest CPU pin ("MADT enabled=N of N") below plus the
# guest's own NPROC marker in stage 4.  Its absence is surfaced as a finding,
# never silently dropped.
if (-not $SvmMode) {
    Need "driver CPU detection line" $com2 '\[Sse42Hv\] detected \d+ logical CPU\(s\)' | Out-Null
} else {
    $cpuMatchSvm = [regex]::Match($com2, '\[Sse42Hv\] detected (\d+) logical CPU\(s\)')
    if (-not $cpuMatchSvm.Success) {
        Write-Output '::warning title=winpe-assert-svm::no "detected N logical CPU(s)" line - the SVM gate did not reach a clean pass to print it (see the gate/refusal lines); the 2-CPU proof is the guest CPU pin + NPROC marker'
    }
}
$bannerOk = $true
if (-not $SvmMode) {
    Need "KAT harness begin"            $com2 '\[KAT\] === Emulator KAT harness begin ===' | Out-Null
    $vmxOk      = Need "driver VMX initialisation" $com2 '\[Sse42Hv\] initialising VMX'
    $selfTestOk = Need "verbose guest self-test"   $com2 '\[Sse42Hv\] === GUEST SELF-TEST PASSED'
    Forbid "guest self-test failure"    $com2 'GUEST SELF-TEST FAILED'
}

$cpuMatch = [regex]::Match($com2, '\[Sse42Hv\] detected (\d+) logical CPU\(s\)')
$detectedCpus = if ($cpuMatch.Success) { [int]$cpuMatch.Groups[1].Value } else { 0 }
$cpuOk = $true
if ($ExpectedCpus -gt 0 -and $cpuMatch.Success -and $detectedCpus -ne $ExpectedCpus) {
    $errors.Add("CPU COUNT: the driver detected $detectedCpus logical CPU(s), the arm configures $ExpectedCpus")
    $cpuOk = $false
}

$driverLines = ([regex]::Matches($com2, '(?m)^\[Sse42Hv\]')).Count
# The SVM backend prints fewer '[Sse42Hv]' lines than the VT-x path (no KAT
# battery, no VMX machine model), so the truncation floor is lower in SVM
# mode; it still catches a capture that stopped at the first line.
$floorLines = if ($SvmMode) { 6 } else { 10 }
$truncated = $driverLines -lt $floorLines
if ($truncated) {
    $errors.Add("driver log looks truncated: only $driverLines '[Sse42Hv]' lines")
}
$stage1 = $katOk -and $bannerOk -and $cpuOk -and (-not $truncated)
if (-not $SvmMode) { $stage1 = $stage1 -and $vmxOk -and $selfTestOk }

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
#
# In SVM mode the "launch" evidence is the SVM backend's own: the deferred
# launch ARMED line (driver entry), the identity-map test, the ExitBootServices
# handoff line, the launch invariant and the first #VMEXIT - the same positive
# proof assert-rig.ps1's svm-linux mode uses.  The VT-x lines ("launching BSP
# guest (VMLAUNCH, deferred)", "exit-summary why=ebs" - the exit dispatcher is
# VmxExit.c) are absent on an AMD boot by design.
# ---------------------------------------------------------------------------
$ebsLine  = $com2 -match '\[Sse42Hv\] ExitBootServices: host state is in reserved memory'
$ebsWhy   = $com2 -match 'exit-summary why=ebs'
$launchOk = $com2 -match '\[Sse42Hv\] launching BSP guest \(VMLAUNCH, deferred\)'
if ($SvmMode) {
    # Selection evidence.  The gate logs once on accept ("backend: gate
    # SELECTED=SVM ...") and again at the launch ("backend: launch
    # SELECTED=... VMX-entry-calls=N SVM-entry-calls=M").  Measured on
    # turion64_tyler (run 49214160069): the launch-time line is the complete
    # record (SVM-entry-calls >= 1, VMX-entry-calls = 0), so it is the one
    # asserted; the gate line is asserted too when present.
    if ($com2 -match '\[Sse42Hv\] backend: gate SELECTED=SVM') {
        Write-Output 'AMD: the gate selected SVM (gate line seen)'
    } else {
        Write-Output '::warning title=winpe-assert-svm::no "backend: gate SELECTED=SVM" line in COM2 - relying on the launch-time record'
    }
    Need "AMD: launch record (SVM entered, VMX never)" `
         $com2 'backend: launch SELECTED=\S+ VMX-entry-calls=0 SVM-entry-calls=[1-9]' | Out-Null
    # Install evidence.  The driver's install line is "CPU gate: AMD-V hardware
    # is usable (...) installing the AMD-V backend" (measured), not the
    # "INSTALLED" wording rig.yml's older arm used.
    Need "AMD: the backend installed"      $com2 'installing the AMD-V backend' | Out-Null
    Need "AMD: deferred launch armed"      $com2 'SVM: deferred launch ARMED' | Out-Null
    Need "AMD: ExitBootServices handoff"   $com2 'SVM: ExitBootServices handoff' | Out-Null
    # The two-CPU proof: the launch guest CPU pin (the MADT the guest parses)
    # and the first #VMEXIT of the launch.  Both measured present.
    Need "AMD: guest CPU pin line"         $com2 'SVM: guest CPU pin - MADT enabled=2 of 2' | Out-Null
    Need "AMD: VMRUN entered the guest"    $com2 "SVM: launch guest's first #VMEXIT code=0x[0-9A-Fa-f]+" | Out-Null
    # The AP park/start markers come from two writers: [AP-PARKED] from the
    # low-memory park stub (COM1) and [AP-START] from SvmApSerialHost (COM2,
    # measured on WinPE run 50348414996, where the AP started and the marker
    # was on COM2 while COM1 only carried [AP-PARKED]).  Accept either stream.
    # Absent until the guest runs the AP bring-up after the handoff, so they
    # are reported, not required, when the cell stopped at the handoff+grace
    # boundary.
    $apPark  = ($com1 -match '\[AP-PARKED\]') -or ($com2 -match '\[AP-PARKED\]')
    $apStart = ($com1 -match '\[AP-START\]') -or ($com2 -match '\[AP-START\]')
    if ($apPark)  { Write-Output 'AMD: the AP was parked ([AP-PARKED])' }
    else { Write-Output '::warning title=winpe-assert-svm::no [AP-PARKED] on COM1/COM2 - the AP park may not have run before the capture ended' }
    if ($apStart) { Write-Output 'AMD: the AP started ([AP-START])' }
    else { Write-Output '::warning title=winpe-assert-svm::no [AP-START] on COM1/COM2 - the AP may not have started before the capture ended' }
    # The identity-map self-test is a required gate: PASS proves the host exit
    # path under a guest-owned CR3 with the guest page tables mapping the PDPT
    # window the guest block sits in (the fix for the 2-CPU turion64_tyler
    # triple fault at driver entry).  FAIL refuses the install; the old
    # FAIL-tolerated run (49214160069) and the AMD-V WinPE run that died at
    # #VMEXIT 0x7F before the fix therefore never proved the cell, so a FAIL or
    # a missing line is a required MISSING here, not a warning.
    Need "AMD: identity map self-test PASS (SVM identity map: PASS)" `
         $com2 'SVM identity map: PASS' | Out-Null
    Forbid "AMD: no VMX initialisation"    $com2 'initialising VMX'
    Forbid "AMD: no VMLAUNCH"              $com2 'VMLAUNCH'
    Forbid "AMD: no VmxInitialize"         $com2 'VmxInitialize'
    Forbid "AMD: no AP-invariant failure"  $com2 'AP invariant FAILED'
    $launchOk = $com2 -match "SVM: launch guest's first #VMEXIT code=0x[0-9A-Fa-f]+"
    $ebsWhy   = $com2 -match 'SVM: ExitBootServices handoff'
}
# Stage 3 EBS evidence, per back-end.  VT-x: the exit-summary ("why=ebs") AND
# the reserved-memory bookkeeping line both print.  SVM: the launch path prints
# "SVM: ExitBootServices handoff" (hw/platform/DxeMain.c, the armed-launch
# branch) - the same line the rig's AMD arm asserts - and the VT-x bookkeeping
# line is NOT printed on the SVM launch, so requiring it here would be wrong.
# Neither back-end's evidence is dropped; each is matched to its own path.
$stage3 = $stage1 -and $stage2 -and $launchOk -and `
          $(if ($SvmMode) { $ebsWhy } else { $ebsLine -and $ebsWhy })

# ---------------------------------------------------------------------------
# stage 4a: the screen.  Read the corrected framebuffer and decide whether it
# is the WinPE desktop with a console window painting text - not the boot
# manager, not a black screen, not a read of guest physical 0.  The numbers are
# reported either way so a red arm says what the screen actually was.
# ---------------------------------------------------------------------------
function Test-Screen {
    param([string]$Path, [string]$Geom)
    $res = [pscustomobject]@{
        Ok = $false; Why = "not measured"; Bytes = 0
        Width = 0; Height = 0; Bpp = 0
        Desktop = 0.0; Dark = 0.0; Bright = 0.0; TextRows = 0
    }
    $m = [regex]::Match($Geom, '^(\d+)x(\d+)x(\d+)$')
    if (-not $m.Success) { $res.Why = "bad -ScreenGeom '$Geom'"; return $res }
    $res.Width = [int]$m.Groups[1].Value
    $res.Height = [int]$m.Groups[2].Value
    $res.Bpp = [int]$m.Groups[3].Value
    if ($res.Bpp -ne 32) { $res.Why = "only 32 bpp captures are understood (got $($res.Bpp))"; return $res }
    if (-not [System.IO.File]::Exists($Path)) { $res.Why = "no framebuffer file at '$Path'"; return $res }
    $w = $res.Width; $h = $res.Height
    $want = $w * $h * 4
    $buf = $null
    $fs = [System.IO.File]::Open($Path, [System.IO.FileMode]::Open,
                                 [System.IO.FileAccess]::Read,
                                 [System.IO.FileShare]::ReadWrite)
    try {
        $res.Bytes = [int64]$fs.Length
        if ($res.Bytes -ne $want) {
            $res.Why = "framebuffer is $($res.Bytes) B, expected $want B for $Geom"
            return $res
        }
        $buf = New-Object byte[] $want
        $read = 0
        while ($read -lt $want) {
            $n = $fs.Read($buf, $read, $want - $read)
            if ($n -le 0) { break }
            $read += $n
        }
        if ($read -ne $want) { $res.Why = "short read $read/$want B"; return $res }
    } finally {
        $fs.Close()
    }

    # Colour classes of the WinPE 26100 boot desktop: the wallpaper teal, the
    # console client's near-black, the console's white text.
    $des = 0; $dark = 0; $bright = 0; $tot = 0
    $minX = $w; $maxX = -1; $minY = $h; $maxY = -1
    for ($y = 0; $y -lt $h; $y += 3) {
        $base = $y * $w * 4
        for ($x = 0; $x -lt $w; $x += 3) {
            $o = $base + $x * 4
            $b = $buf[$o]; $g = $buf[$o + 1]; $r = $buf[$o + 2]
            $tot++
            if ($r -ge -10 -and $r -le 46 -and $g -ge 80 -and $g -le 150 -and $b -ge 135 -and $b -le 205) { $des++ }
            if ($r -le 26 -and $g -le 26 -and $b -le 26) {
                $dark++
                if ($x -lt $minX) { $minX = $x }
                if ($x -gt $maxX) { $maxX = $x }
                if ($y -lt $minY) { $minY = $y }
                if ($y -gt $maxY) { $maxY = $y }
            }
            if ($r -ge 200 -and $g -ge 200 -and $b -ge 200) { $bright++ }
        }
    }
    $res.Desktop = $des / $tot; $res.Dark = $dark / $tot; $res.Bright = $bright / $tot

    # The console client is a huge near-black rectangle on the WinPE desktop.
    # A text row is white pixels inside it, left of the scrollbar/border.  The
    # bar is 5 rows (two prompt lines) on a settled console, but the window is
    # painted BEFORE startnet's commands finish: the hosted run captured it
    # with one row (the cursor) and the title bar already said
    # "cmd.exe - startnet.cmd".  One row is the console; zero is not.
    $textRows = 0
    if ($maxX -gt $minX -and $maxY -gt $minY) {
        $x0 = $minX + 10
        $x1 = [Math]::Min($minX + 700, $maxX - 40)
        $y0 = $minY + 5
        $y1 = [Math]::Min($minY + 300, $maxY - 5)
        for ($y = $y0; $y -le $y1; $y++) {
            $base = $y * $w * 4
            $n = 0
            for ($x = $x0; $x -le $x1; $x += 2) {
                $o = $base + $x * 4
                if ($buf[$o + 2] -ge 200 -and $buf[$o + 1] -ge 200 -and $buf[$o] -ge 200) { $n++ }
            }
            if ($n -ge 3) { $textRows++ }
        }
    }
    $res.TextRows = $textRows

    $ok = ($res.Desktop -ge 0.15 -and $res.Desktop -le 0.65) -and
          ($res.Dark    -ge 0.20 -and $res.Dark    -le 0.70) -and
          ($res.Bright  -ge 0.0015 -and $res.Bright -le 0.06) -and
          ($res.TextRows -ge 1)
    $res.Ok = $ok
    if ($ok) {
        $res.Why = "WinPE desktop with a console window: {0:P1} desktop, {1:P1} console client, {2:P2} text, {3} text rows" -f `
            $res.Desktop, $res.Dark, $res.Bright, $res.TextRows
    } else {
        $res.Why = ("not the WinPE console: {0:P1} desktop, {1:P1} dark, {2:P2} bright, {3} text rows" -f `
            $res.Desktop, $res.Dark, $res.Bright, $res.TextRows)
    }
    return $res
}

$screen = $null
if ($Framebuffer -ne "") {
    $screen = Test-Screen -Path $Framebuffer -Geom $ScreenGeom
    Write-Output ("stage 4 screen    : {0}  ({1})" -f $(if ($screen.Ok) { "PASS" } else { "FAIL" }), $screen.Why)
} else {
    Write-Output "stage 4 screen    : not measured (no -Framebuffer)"
}

# ---------------------------------------------------------------------------
# stage 4b: the guest's own marker, read back out of the disk image bytes.
# startnet.cmd writes "<prefix>-<n>-<n>" to every volume it has a letter for,
# so the file is on the FAT32 volume this firmware booted from.  The prefix is
# per run (the run id) and the suffix is cmd's %RANDOM%, which is not known to
# the host: the string can only be there because the guest wrote it.
# ---------------------------------------------------------------------------
function Find-DiskMarker {
    param([string]$Path, [string]$Prefix)
    $res = [pscustomobject]@{ Found = $false; Marker = ""; Bytes = 0; Why = ""; DiskText = "" }
    if ($Prefix -eq "") { $res.Why = "no -MarkerPrefix given"; return $res }
    if (-not [System.IO.File]::Exists($Path)) { $res.Why = "no disk image at '$Path'"; return $res }
    $pattern = [regex]::Escape($Prefix) + '-\d{1,5}-\d{1,5}'
    # The marker file that carries the CPU count is the startnet line
    # "<marker> NPROC=<n>" (WINPE-MARK.TXT); the ladder journal starts with
    # "<marker> VGPU-LADDER-START" and has no NPROC.  The raw scan's FIRST
    # marker hit is not necessarily the marker file: run 50538223229 (flat
    # NTFS X: layout) wrote no WINPE-MARK.TXT at all (the volume loop omitted
    # X:) and the scan hit the journal's first line, so the 256-byte tail had
    # no NPROC and the stage-4 CPU count failed even though the console showed
    # "[startnet] MARK=... NPROC=2".  Keep scanning for the NPROC form and
    # return that occurrence; fall back to the first hit.
    $nprocPattern = '(' + $pattern + ') NPROC=(\d+)'
    $chunk = 4MB
    $overlap = 128
    $fs = [System.IO.File]::Open($Path, [System.IO.FileMode]::Open,
                                 [System.IO.FileAccess]::Read,
                                 [System.IO.FileShare]::ReadWrite)
    try {
        $res.Bytes = [int64]$fs.Length
        $buf = New-Object byte[] ($chunk + $overlap)
        $carry = 0
        $firstFound = $false
        $firstMarker = ""
        $firstText = ""
        while ($true) {
            $n = $fs.Read($buf, $carry, $chunk)
            if ($n -le 0) { break }
            $len = $carry + $n
            $text = [System.Text.Encoding]::ASCII.GetString($buf, 0, $len)
            if (-not $firstFound) {
                $m = [regex]::Match($text, $pattern)
                if ($m.Success) {
                    $firstFound = $true
                    $firstMarker = $m.Value
                    $tail = [Math]::Min($len, $m.Index + 256)
                    $firstText = $text.Substring($m.Index, $tail - $m.Index)
                }
            }
            $nm = [regex]::Match($text, $nprocPattern)
            if ($nm.Success) {
                $res.Found = $true
                $res.Marker = $nm.Groups[1].Value
                $tail = [Math]::Min($len, $nm.Index + 256)
                $res.DiskText = $text.Substring($nm.Index, $tail - $nm.Index)
                return $res
            }
            # Keep the tail in case the marker straddles a chunk boundary.
            if ($len -gt $overlap) {
                [Array]::Copy($buf, $len - $overlap, $buf, 0, $overlap)
                $carry = $overlap
            } else {
                $carry = $len
            }
        }
        if ($firstFound) {
            $res.Found = $true
            $res.Marker = $firstMarker
            $res.DiskText = $firstText
            return $res
        }
    } finally {
        $fs.Close()
    }
    $res.Why = "the marker '$Prefix-<n>-<n>' is not in the $([math]::Round($res.Bytes/1MB,1)) MB disk image"
    return $res
}

$marker = $null
if ($DiskImage -ne "" -or $MarkerPrefix -ne "") {
    $marker = Find-DiskMarker -Path $DiskImage -Prefix $MarkerPrefix
    Write-Output ("stage 4 marker    : {0}  ({1})" -f $(if ($marker.Found) { "PASS" } else { "FAIL" }),
        $(if ($marker.Found) { $marker.Marker } else { $marker.Why }))
    # The 2-CPU cells assert the guest's own CPU count: startnet.cmd writes
    # "<marker> NPROC=<n>" to WINPE-MARK.TXT, so the count sits in the same
    # bytes the marker scan reads.  A 1-CPU guest on a 2-CPU arm fails here.
    if ($ExpectedCpus -gt 0 -and $marker.Found) {
        $nprocPattern = [regex]::Escape($marker.Marker) + ' NPROC=(\d+)'
        $nprocMatch = [regex]::Match($marker.DiskText, $nprocPattern)
        if (-not $nprocMatch.Success) {
            $errors.Add("CPU COUNT: the guest marker carries no 'NPROC=<n>' - the guest did not report its processor count")
        } elseif ([int]$nprocMatch.Groups[1].Value -ne $ExpectedCpus) {
            $errors.Add("CPU COUNT: the guest reported NPROC=$($nprocMatch.Groups[1].Value), the arm configures $ExpectedCpus")
        } else {
            Write-Output ("stage 4 nproc     : PASS  (the guest reported NPROC={0}, matching the arm's {1} vCPU(s))" -f `
                $nprocMatch.Groups[1].Value, $ExpectedCpus)
        }
    }
} else {
    Write-Output "stage 4 marker    : not measured (no -DiskImage/-MarkerPrefix)"
}

$consoleSeen = ($screen -ne $null) -and $screen.Ok -and ($marker -ne $null) -and $marker.Found
$stage4 = $consoleSeen
if ($RequireConsole -and $Png -ne "" -and -not [System.IO.File]::Exists($Png)) {
    $errors.Add("MISSING: the console PNG '$Png' - the framebuffer was never rendered")
}

# ---------------------------------------------------------------------------
# stage 5: the guest's own S3 ladder evidence, read back out of winpe.img.
#
# The WinPE S3 cells boot with BX_VIRTIO_GPU=1, so the patch-0018 virtio-gpu
# device is present and the device-gated startnet ladder runs in the same
# guest run: it records the `powercfg /a` probe, then attempts SetSuspendState
# THREE times (cycles 1, 2 and 3), writing a pre-sleep and a post-sleep marker
# for each cycle, then the ladder-done marker, and copies the journal to every
# lettered volume.  The boot step reads that journal back out of the disk
# image bytes into vgpu-s3-journal.txt and passes it as -S3Journal.  This stage
# requires the GUEST's OWN markers in it; the Bochs log or the host's stop
# reason is never substituted for them.
#
# The read-back is a RAW 64 KiB linear window from the cell's anchor, not a
# FAT walk: a window that spilled into freed clusters can carry the OTHER
# cell's journal, or a fragmented mix of both (measured: the genuine older AMD
# captures already mixed AMD2 and stale VTX2 clusters).  Run 50508833570
# (807aa67) is the failure this guards: the AMD-V capture had one AMD2 line and
# then the VT-x journal, and the stale "-VTX2-... VGPU-LADDER-DONE" passed
# stage 5 while the AMD-V guest had been stopped 2 s after its first journal
# write (docs/WINPE_VGPU_S3.md §3.18).  -MarkerPrefix carries the cell token
# ("...-VTX2" / "...-AMD2"): the VGPU-* marker lines for all three cycles must
# carry THIS cell's expanded marker, and stage 5b needs this cell's own
# VGPU-POWERCFG-DONE line (written after the PnP workaround, before the
# viogpudo sections) so the generic binding sections cannot be the previous
# cell's.  Foreign bytes in the window are reported as a note, not a pass.
# ---------------------------------------------------------------------------
# Three suspend/resume cycles: each cycle N carries its own BEFORE-SLEEP and
# AFTER-SLEEP(rc=0) marker; LADDER-DONE is emitted once after cycle 3.
$s3Markers = [ordered]@{
    'VGPU-LADDER-START'             = 'VGPU-LADDER-START'
    'VGPU-BEFORE-SLEEP cycle=1'     = 'VGPU-BEFORE-SLEEP cycle=1'
    'VGPU-AFTER-SLEEP rc=0 cycle=1' = 'VGPU-AFTER-SLEEP rc=0 cycle=1'
    'VGPU-BEFORE-SLEEP cycle=2'     = 'VGPU-BEFORE-SLEEP cycle=2'
    'VGPU-AFTER-SLEEP rc=0 cycle=2' = 'VGPU-AFTER-SLEEP rc=0 cycle=2'
    'VGPU-BEFORE-SLEEP cycle=3'     = 'VGPU-BEFORE-SLEEP cycle=3'
    'VGPU-AFTER-SLEEP rc=0 cycle=3' = 'VGPU-AFTER-SLEEP rc=0 cycle=3'
    'VGPU-LADDER-DONE'              = 'VGPU-LADDER-DONE'
    '=== powercfg /a ==='           = '=== powercfg /a ==='
}
# The cell token from -MarkerPrefix: "...-VTX2" or "...-AMD2".
$cellTag = ""
if ($MarkerPrefix -match '-(VTX2|AMD2)$') { $cellTag = $Matches[1] }
$otherTag = ""
if ($cellTag -eq 'VTX2') { $otherTag = 'AMD2' }
elseif ($cellTag -eq 'AMD2') { $otherTag = 'VTX2' }
$s3JournalText = ""
$s3Measured = $false
if ($S3Journal -ne "") {
    $s3JournalText = Read-Text $S3Journal
    $s3Measured = [System.IO.File]::Exists($S3Journal)
}
$s3Missing = @()
$journalHasForeign = $false
if ($s3Measured) {
    if (($otherTag -ne "") -and ($s3JournalText -match ('-' + $otherTag + '-'))) {
        $journalHasForeign = $true
    }
    foreach ($s3Want in $s3Markers.Keys) {
        $s3Val = $s3Markers[$s3Want]
        if (($cellTag -ne "") -and $s3Val.StartsWith('VGPU-')) {
            # The marker lines carry the guest's own %MARK%: require THIS
            # cell's expanded marker, not a stale line from the other cell.
            $s3Pat = [regex]::Escape($MarkerPrefix) + '-\d{1,5}-\d{1,5} ' + [regex]::Escape($s3Val)
            if (-not [regex]::IsMatch($s3JournalText, $s3Pat)) { $s3Missing += $s3Want }
        } elseif (-not $s3JournalText.Contains($s3Val)) {
            $s3Missing += $s3Want
        }
    }
}
$stage5 = $s3Measured -and ($s3Missing.Count -eq 0)
if ($s3Measured) {
    $stage5Why = if ($stage5) { "the guest's own journal carries all nine S3 markers (three suspend/resume cycles)" }
                  elseif ($cellTag -ne "") { "the guest's journal lacks: $($s3Missing -join ', ') (each VGPU-* line must carry this cell's -$cellTag- marker)" }
                  else { "the guest's journal lacks: $($s3Missing -join ', ')" }
    Write-Output ("stage 5 s3 ladder : {0}  ({1})" -f $(if ($stage5) { "PASS" } else { "FAIL" }), $stage5Why)
    if ($journalHasForeign) {
        Write-Output ("note: the raw 64 KiB journal window also contains -$otherTag- bytes (fragmented/stale clusters); only -$cellTag- lines count as this cell's evidence")
    }
} elseif ($RequireS3) {
    Write-Output ("stage 5 s3 ladder : FAIL  ({0})" -f `
        $(if ($S3Journal -eq "") { "no -S3Journal was passed" } else { "no S3 journal at '$S3Journal'" }))
} else {
    Write-Output "stage 5 s3 ladder : not measured (no -S3Journal)"
}

# ---------------------------------------------------------------------------
# stage 5b: the virtio-gpu bound to viogpudo (added 2026-12-18).
#
# The INF match is not enough: run 50384596883 (71a60e0) fixed the subsystem
# ID (the guest enumerated SUBSYS_11001AF4 and PnP matched oem0.inf /
# viogpudo.inf), but the device was left at Problem 18 (CM_PROB_REINSTALL) /
# 0xC0000493 (STATUS_PNP_REBOOT_REQUIRED) - the WinPE ADK 26100+ PnP
# regression - so viogpudo.sys was never installed.  The ladder applies the
# documented workaround (remove the problem node, rescan) before its probes.
# These checks read the guest's own journal and require the binding, so a
# regression of the subsystem ID, the INF match or the workaround is a red
# cell.  Only the virtio-gpu ladder journals carry these sections.
# ---------------------------------------------------------------------------
$stage5b = $null
$s3BindingWhy = @()
if ($s3Measured -and $s3JournalText.Contains('=== viogpudo driver presence ===')) {
    $stage5b = $true
    if ($s3JournalText.Contains('SUBSYS_1AF41100')) {
        $stage5b = $false; $s3BindingWhy += 'the device enumerates SUBSYS_1AF41100 (the old swapped subsystem words)'
    }
    if (-not $s3JournalText.Contains('SUBSYS_11001AF4')) {
        $stage5b = $false; $s3BindingWhy += 'the device does not enumerate SUBSYS_11001AF4'
    }
    if ($s3JournalText -notmatch '(?m)^viogpudo\.sys PRESENT') {
        $stage5b = $false; $s3BindingWhy += 'viogpudo.sys is not in System32\drivers'
    }
    if ($s3JournalText -match 'no VioGpuDod binding under the Display class') {
        $stage5b = $false; $s3BindingWhy += 'no VioGpuDod binding under the Display class'
    }
    if ($s3JournalText -match 'VioGpuDod service key ABSENT') {
        $stage5b = $false; $s3BindingWhy += 'the VioGpuDod service key is absent'
    }
    $afterNeedle = '=== virtio-gpu device state after the PnP workaround ==='
    $afterIdx = $s3JournalText.IndexOf($afterNeedle)
    if ($afterIdx -lt 0) {
        $stage5b = $false; $s3BindingWhy += 'the journal has no post-workaround device listing'
    } else {
        $after = $s3JournalText.Substring($afterIdx + $afterNeedle.Length)
        $nextSec = $after.IndexOf("`n=== ")
        if ($nextSec -ge 0) { $after = $after.Substring(0, $nextSec) }
        if ($after -notmatch '(?m)^Status:\s+Started\s*$') {
            $stage5b = $false; $s3BindingWhy += 'the virtio-gpu does not report Status: Started after the PnP workaround'
        }
        if ($after -match 'Problem Code:') {
            $stage5b = $false; $s3BindingWhy += 'the virtio-gpu still reports a problem after the PnP workaround'
        }
    }
    # The binding alone is not enough: the driver must also bring its virtio
    # queues up.  Run 50431021911 (dc9449b) measured a device that bound
    # (Status: Started, the VGA handoff cleared the Graphics blocker) while
    # the guest's virtio init had failed: no queue_enable and no DRIVER_OK
    # in the Bochs log (the device reported QueueSize 0), so no resource,
    # scanout or transfer reached it and the WinPE console stayed in the
    # driver's own memory.  Require the queues and DRIVER_OK.
    if ($log -notmatch 'virtio-gpu: queue 0 enabled') {
        $stage5b = $false; $s3BindingWhy += 'the driver never enabled the virtio-gpu ctrl queue'
    }
    if ($log -notmatch 'virtio-gpu: queue 1 enabled') {
        $stage5b = $false; $s3BindingWhy += 'the driver never enabled the virtio-gpu cursor queue'
    }
    if ($log -notmatch 'virtio-gpu: DRIVER_OK') {
        $stage5b = $false; $s3BindingWhy += 'the driver never set DRIVER_OK on the virtio-gpu (its virtio queues did not come up)'
    }
    if ($cellTag -ne "") {
        # The binding sections above are generic text: a raw journal window
        # that holds the OTHER cell's complete ladder satisfies them too (run
        # 50508833570: the AMD-V capture's binding sections were the VT-x
        # cell's).  This cell's own VGPU-POWERCFG-DONE line is written right
        # after the PnP workaround and before the viogpudo sections, so its
        # absence means the guest never reached them and the sections in the
        # window are not this cell's evidence.
        $ownPowercfg = [regex]::Escape($MarkerPrefix) + '-\d{1,5}-\d{1,5} VGPU-POWERCFG-DONE'
        if (-not [regex]::IsMatch($s3JournalText, $ownPowercfg)) {
            $stage5b = $false
            $s3BindingWhy += "the journal has no -$cellTag- marked VGPU-POWERCFG-DONE line, so the binding sections in the raw window are not this cell's (stale bytes from the previous cell)"
        }
    }
}
if ($null -ne $stage5b) {
    Write-Output ("stage 5 viogpudo  : {0}  ({1})" -f $(if ($stage5b) { "PASS" } else { "FAIL" }),
        $(if ($stage5b) { "SUBSYS_11001AF4, viogpudo.sys present, VioGpuDod bound to the Display class, device Status: Started, virtio queues enabled and DRIVER_OK" }
          else { $s3BindingWhy -join '; ' }))
} elseif ($RequireS3) {
    $stage5b = $false
}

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
    $why = if ($SvmMode) {
        if (-not $ebsWhy) { "no 'SVM: ExitBootServices handoff'" }
        elseif (-not $launchOk) { "no SVM first-#VMEXIT line" }
        else { "stage 1 or 2 failed" }
    } else {
        if (-not $ebsLine) { "no '[Sse42Hv] ExitBootServices: host state is in reserved memory'" }
        elseif (-not $ebsWhy) { "no 'exit-summary why=ebs'" }
        elseif (-not $launchOk) { "no deferred-launch line" }
        else { "stage 1 or 2 failed" }
    }
    $errors.Add("MISSING: stage 3 (Windows loader ExitBootServices) - -RequireLoader was passed, $why")
    $gateFailed = $true
}
if ($RequireConsole -and -not $stage4) {
    $why = @()
    if ($screen -eq $null) { $why += "no framebuffer was captured" }
    elseif (-not $screen.Ok) { $why += "the screen is not the WinPE console ($($screen.Why))" }
    if ($marker -eq $null) { $why += "no disk marker was looked for" }
    elseif (-not $marker.Found) { $why += "the guest did not write its marker ($($marker.Why))" }
    $errors.Add("MISSING: stage 4 (WinPE console) - -RequireConsole was passed, " + ($why -join "; "))
    $gateFailed = $true
}
if ($RequireS3 -and -not $stage5) {
    $why = @()
    if ($S3Journal -eq "") { $why += "no -S3Journal was passed" }
    elseif (-not $s3Measured) { $why += "no S3 journal at '$S3Journal'" }
    else { $why += "the guest's journal lacks: " + ($s3Missing -join ', ') }
    if ($journalHasForeign) { $why += "the raw 64 KiB window also contains -$otherTag- bytes (stale/fragmented clusters) - only -$cellTag- lines count" }
    $errors.Add("MISSING: stage 5 (S3 ladder) - -RequireS3 was passed, " + ($why -join "; "))
    $gateFailed = $true
}
if ($RequireS3 -and ($stage5b -eq $false)) {
    $why5b = if ($s3BindingWhy.Count -gt 0) { $s3BindingWhy -join '; ' }
              else { 'the journal has no viogpudo binding sections' }
    $errors.Add("MISSING: stage 5b (viogpudo binding) - the virtio-gpu did not bind: " + $why5b)
    $gateFailed = $true
}

$cpuText = if ($detectedCpus -gt 0) { "$detectedCpus vCPU(s)" } else { "no CPU line" }
$bootMgrText = if ($stage2) { $bootMgrMatch.Groups[1].Value.Trim() } else { '-' }

Write-Output ""
Write-Output "=== Windows guest stage report ==="
$stage1Text = if ($SvmMode) {
    "SVM backend; no KAT battery (VT-x only); $driverLines driver lines"
} else {
    "KAT $katTotal/$floor floor, $driverLines driver lines"
}
Write-Output ("stage 1 driver    : {0}  ({1}, {2})" -f `
    $(if ($stage1) { "PASS" } else { "FAIL" }), $stage1Text, $cpuText)
Write-Output ("stage 2 bootmgr   : {0}  ({1})" -f `
    $(if ($stage2) { "PASS" } else { "FAIL" }), `
    $(if ($stage2) { "BDS started '$bootMgrText' from the WinPE disk" } else { "BDS started no boot option" }))
Write-Output ("stage 3 loader    : {0}  ({1})" -f `
    $(if ($stage3) { "PASS" } else { "not reached" }), `
    $(if ($stage3) { "ExitBootServices reached by the Windows OS loader, why=ebs" } else { "no ExitBootServices from the Windows OS loader" }))
Write-Output ("stage 4 console   : {0}  ({1})" -f `
    $(if ($stage4) { "PASS" } else { "FAIL" }), `
    $(if ($stage4) { "screen shows the console and the guest wrote its disk marker" } else { "screen and/or disk marker did not show the console" }))
Write-Output ("stage 5 s3 ladder : {0}  ({1})" -f `
    $(if ($stage5) { "PASS" } else { "FAIL" }), `
    $(if ($stage5) { "the guest's own S3 journal has LADDER-START, BEFORE-SLEEP and AFTER-SLEEP rc=0 for cycles 1, 2 and 3, LADDER-DONE and powercfg /a" } else { "the guest's S3 ladder evidence is missing or incomplete" }))
Write-Output ("required now      : stage 1-2{0}{1}{2}{3}" -f `
    $(if ($RequireLoader) { ", stage 3" } else { "" }), $(if ($RequireConsole) { ", stage 4" } else { "" }), $(if ($RequireS3) { ", stage 5" } else { "" }), $(if ($RequireS3) { ", stage 5b (viogpudo bound)" } else { "" }))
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
$deepest = if ($stage4) { "the WinPE console is on the corrected framebuffer and the guest wrote its disk marker" }
           elseif ($stage3) { "the Windows OS loader reached ExitBootServices; the console stage is out of the boot budget" }
           else { "the Windows Boot Manager was started from the WinPE disk; the loader/console stages are out of the boot budget" }
$kathText = if ($SvmMode) { "SVM backend installed and the guest launched via VMRUN" }
            else { "KAT $katTotal/0 and driver entry path" }
$s3Pass = if ($stage5) {
    "; the guest's own S3 ladder journal is complete for three suspend/resume cycles (VGPU-LADDER-START, VGPU-BEFORE-SLEEP and VGPU-AFTER-SLEEP rc=0 cycle=1..3, VGPU-LADDER-DONE, powercfg /a)"
} else { "" }
if ($stage5b) {
    $s3Pass += "; viogpudo bound (SUBSYS_11001AF4, viogpudo.sys present, VioGpuDod Display-class device, Status: Started)"
}
Write-Output "WINPE ASSERTION: PASS - $kathText; $deepest; no crash, panic or reset marker$s3Pass"
exit 0
