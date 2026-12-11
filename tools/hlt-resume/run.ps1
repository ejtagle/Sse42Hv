# run.ps1 -- the section-18 resumable-guest-HLT proof: idle -> wake -> resume
# -> progress, six times, in the launched guest, and then the guest keeps
# running to its normal completion marker.
#
# The firmware must be built from this tree with the driver staged at
# SSE42HV_SVM_LAUNCH=1 and the CiLauncher's CI_LAUNCHER_HLT_IDLE block enabled
# (see the round's notes: the staged copy is flipped, the committed default
# stays 0).  The rig is the 2-CPU OVMF/CiLauncher one the other SVM rounds use,
# turion64_tyler (K8 rev G, SVM, no NPT), 1024 MiB.
#
#   powershell -File tools\hlt-resume\run.ps1 -Firmware out\rig\OVMF-ci-launcher.fd
#
# Evidence: com1.out (launcher/guest), com2.out (driver), bochs.log,
# stdout/stderr, and a PASS/FAIL verdict this script computes from the logs.
[CmdletBinding()]
param(
    [string]$Firmware = "",
    [string]$OutDir = "E:\dsh-bochstest\hlt\run",
    [string]$Bochs = "E:\ap-bringup\bin\bochs-svm.exe",
    [int]$TimeoutSec = 300
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
if ($Firmware -eq "") { $Firmware = Join-Path $repo 'out\rig\OVMF-ci-launcher.fd' }
if (-not (Test-Path $Firmware)) { throw "missing firmware: $Firmware" }
if (-not (Test-Path $Bochs)) { throw "missing Bochs (SVM-enabled): $Bochs" }

New-Item -ItemType Directory -Force $OutDir | Out-Null
Copy-Item $Firmware (Join-Path $OutDir 'OVMF.fd') -Force
$bios = 'C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\edkenv\Bochs\bochs\bios'
@"
megs: 1024
romimage: file="$OutDir\OVMF.fd", address=0xFFC00000
vgaromimage: file="$bios\VGABIOS-lgpl\VGABIOS-lgpl-latest.bin"
cpu: count=2, model=turion64_tyler, ips=400000000
display_library: nogui
vga: extension=vbe
fw_cfg: enabled=1
com1: enabled=1, mode=file, dev="$OutDir\com1.out"
com2: enabled=1, mode=file, dev="$OutDir\com2.out"
log: "$OutDir\bochs.log"
port_e9_hack: enabled=1
panic: action=report
error: action=report
clock: sync=none, time0=local
"@ | Set-Content -Encoding ascii (Join-Path $OutDir 'hlt.bochsrc')

foreach ($f in @('com1.out','com2.out','bochs.log','stdout.txt','stderr.txt')) {
    Remove-Item (Join-Path $OutDir $f) -ErrorAction SilentlyContinue
}
Remove-Item "$OutDir\OVMF.fd.lock" -ErrorAction SilentlyContinue

function Read-Shared([string]$Path) {
    if (-not [IO.File]::Exists($Path)) { return "" }
    try {
        $fs = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read,
                              [IO.FileShare]::ReadWrite)
    } catch { return "" }
    $sr = New-Object IO.StreamReader($fs)
    $t = $sr.ReadToEnd(); $sr.Close(); $fs.Close(); return $t
}

$com1 = Join-Path $OutDir 'com1.out'
$com2 = Join-Path $OutDir 'com2.out'
$sw = [Diagnostics.Stopwatch]::StartNew()
$p = Start-Process -FilePath $Bochs -ArgumentList '-q','-f',(Join-Path $OutDir 'hlt.bochsrc') -PassThru `
    -RedirectStandardOutput (Join-Path $OutDir 'stdout.txt') `
    -RedirectStandardError  (Join-Path $OutDir 'stderr.txt')
$marker = $false
$deadline = (Get-Date).AddSeconds($TimeoutSec)
while ((Get-Date) -lt $deadline) {
    Start-Sleep -Milliseconds 250
    $txt = Read-Shared $com1
    if ($txt -match 'guest workload done') { $marker = $true; break }
    if ($p.HasExited) { break }
}
if (-not $p.HasExited) { try { $p.Kill() } catch {} }
$sw.Stop()

$t1 = Read-Shared $com1
$t2 = Read-Shared $com2

Write-Host ("=== bochs markerSeen={0} wall={1:N1}s ===" -f $marker, $sw.Elapsed.TotalSeconds)
Write-Host "=== COM1 (guest) - the HLT idle/wake lines and the tail ==="
($t1 -split "`n" | Where-Object { $_ -match 'HLT idle|guest workload|AP proof|AP-start PASS|ExitBootServices returned|CPUID.40000000H' }) -join "`n"
Write-Host "=== COM2 (driver) - the HLT exit lines, the launch STOPPED line (if any), the M3 summary ==="
($t2 -split "`n" | Where-Object { $_ -match 'HLT idle|STOPPED|SVM M3|launch exits|deferred launch' }) -join "`n"
Write-Host "=== COM1 tail ==="
($t1 -split "`n" | Select-Object -Last 8) -join "`n"
Write-Host "=== COM2 tail ==="
($t2 -split "`n" | Select-Object -Last 12) -join "`n"

$wakes    = ([regex]::Matches($t1, 'HLT idle/wake ')).Count
$passLine = $t1 -match 'HLT idle test PASS'
$stopped  = $t2 -match 'deferred launch guest STOPPED'
Write-Host ("=== verdict: wakes={0} passLine={1} stopped={2} marker={3} ===" -f $wakes, $passLine, $stopped, $marker)
if ($wakes -ge 6 -and $passLine -and $marker -and (-not $stopped)) {
    Write-Host "HLT-RESUME: PASS - 6 guest HLTs each stopped the guest, an interrupt resumed it, and the guest kept running"
    exit 0
}
Write-Host "HLT-RESUME: FAIL - see the logs above"
exit 1
