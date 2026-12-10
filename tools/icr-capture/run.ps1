# run.ps1 -- the local 2-CPU Bochs rig for the ICR-capture proof.
#
#   .\run.ps1 -Bochs E:\icr-capture\bochs-svm.exe `
#             -Firmware ..\..\out\icr-rig\OVMF-ci-launcher.fd `
#             -Out E:\icr-capture\run1
#
# The firmware is the CI launcher image built by
# .github/scripts/prepare-ovmf.ps1 -Variant launcher -SvmLaunch with
# CI_LAUNCHER_AP_PROOF=1: OVMF with Sse42HvDxe and CiLauncher embedded.  The
# launcher plays the OS's AP-start sequence in guest mode (see
# hw/ci/launcher/CiLauncher.c, CI_LAUNCHER_AP_START).
#
# Outputs: com1.out (launcher markers), com2.out (driver DEBUG + the
# [AP-...] evidence), bochs.log, stdout.txt/stderr.txt, and a live
# com1.snapshot.txt / com2.snapshot.txt taken when the completion marker is
# seen.  The wall time is the number the task asks for: a Bochs #VMEXIT is
# ~200 us of host time, so the arming must not be left on for a whole OS boot.
#
# Bochs keeps the serial files open with a share mode PowerShell's Get-Content
# does not use, so the live copy is read through FileShare.ReadWrite.  The run
# stops on the launcher's completion marker instead of waiting out the timeout.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Bochs,
    [Parameter(Mandatory = $true)][string]$Firmware,
    [Parameter(Mandatory = $true)][string]$Out,
    [int]$Seconds = 900,
    [int]$Cpus = 2,
    [string]$Marker = 'guest workload done',
    [string]$BiosRoot = 'C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\edkenv\Bochs\bochs\bios'
)
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force $Out | Out-Null
$Out = (Resolve-Path $Out).Path

$fd         = Join-Path $Out 'OVMF.fd'
$com1       = Join-Path $Out 'com1.out'
$com2       = Join-Path $Out 'com2.out'
$log        = Join-Path $Out 'bochs.log'
$stdout     = Join-Path $Out 'stdout.txt'
$stderr     = Join-Path $Out 'stderr.txt'
$cfg        = Join-Path $Out 'icr.bochsrc'

function Read-SharedText([string]$Path) {
    try {
        $fs = [System.IO.File]::Open($Path, 'Open', 'Read', 'ReadWrite')
        try {
            $sr = New-Object System.IO.StreamReader($fs)
            return $sr.ReadToEnd()
        } finally { $fs.Close() }
    } catch { return '' }
}

Copy-Item $Firmware $fd -Force
# The ROM must end at 4 GiB.  OVMF's 4 MiB fd therefore loads at 0xFFC00000;
# a hard-coded 0xFFE00000 only fits a 2 MiB image and Bochs panics on the
# overlap ("System BIOS must end at 0xfffff or 0xffffffff").
$romAddress = 0x100000000 - (Get-Item $fd).Length
Remove-Item $com1, $com2, $log, $stdout, $stderr, $cfg -ErrorAction SilentlyContinue
Get-ChildItem $Out -Filter '*.lock' -ErrorAction SilentlyContinue | Remove-Item -Force

@"
megs: 1024
romimage: file="$fd", address=0x{0:X8}
vgaromimage: file="$BiosRoot\VGABIOS-lgpl\VGABIOS-lgpl-latest.bin"
cpu: count=$Cpus, model=turion64_tyler, ips=400000000
display_library: nogui
vga: extension=vbe
fw_cfg: enabled=1
com1: enabled=1, mode=file, dev="$com1"
com2: enabled=1, mode=file, dev="$com2"
log: "$log"
port_e9_hack: enabled=1
panic: action=report
error: action=report
clock: sync=none, time0=local
"@ -f $romAddress | Set-Content -Encoding ascii $cfg

Write-Host "=== bochs $Bochs"
Write-Host "=== cpu=$Cpus ips=400M firmware=$Firmware"
$sw = [Diagnostics.Stopwatch]::StartNew()
$p = Start-Process -FilePath $Bochs -ArgumentList '-q', '-unlock', '-f', $cfg -PassThru `
        -RedirectStandardOutput $stdout -RedirectStandardError $stderr

$deadline = (Get-Date).AddSeconds($Seconds)
$seen     = $false
$timedOut = $false
while (-not $p.HasExited) {
    if ((Get-Date) -gt $deadline) { $timedOut = $true; break }
    Start-Sleep -Milliseconds 1000
    $text = Read-SharedText $com1
    if ($text.Contains($Marker)) { $seen = $true; break }
}
# Snapshot live evidence before closing the process: Bochs's stdio buffering
# can leave the on-disk files empty until it is gone.
$com1Snap = Join-Path $Out 'com1.snapshot.txt'
$com2Snap = Join-Path $Out 'com2.snapshot.txt'
if (Test-Path $com1) { Set-Content -Path $com1Snap -Value (Read-SharedText $com1) -Encoding ascii }
if (Test-Path $com2) { Set-Content -Path $com2Snap -Value (Read-SharedText $com2) -Encoding ascii }
if (-not $p.HasExited) { try { $p.Kill() } catch {} ; $p.WaitForExit(5000) | Out-Null }
$sw.Stop()
Write-Host ("=== bochs exit={0} markerSeen={1} timedOut={2} wall={3:N1}s" -f `
    $(if ($p.HasExited) { $p.ExitCode } else { 'killed' }), $seen, $timedOut,
    $sw.Elapsed.TotalSeconds)

foreach ($f in @($com1, $com2)) {
    if (Test-Path $f) {
        $snap = Join-Path $Out (((Split-Path $f -Leaf) -replace '\.out$', '.snapshot.txt'))
        $snapLen = if (Test-Path $snap) { (Get-Item $snap).Length } else { 0 }
        Write-Host "--- $f ($((Get-Item $f).Length) B, snapshot $snapLen B) ---"
        Get-Content $f -Tail 40
    }
}
