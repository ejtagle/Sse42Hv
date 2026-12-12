# run-product.ps1 -- run the 2-CPU OVMF/CiLauncher rig that exercises the
# product path: parked AP -> INIT -> AP's NMI doorbell -> #VMEXIT(0x61) ->
# PAUSE/RDTSC arm -> ICR capture -> AP started at VV<<12 -> guest marker.
#
# Stops on the launcher's completion marker (or the timeout) and reports wall
# time and the exit fingerprint.  Evidence: com1.out (launcher), com2.out
# (driver), bochs.log, stdout/stderr.
[CmdletBinding()]
param(
    [string]$Firmware = "",
    [string]$OutDir = "G:\nmi-doorbell\run-prod",
    [string]$Bochs = "G:\ap-bringup\bin\bochs-svm.exe",
    [int]$TimeoutSec = 240
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
if ($Firmware -eq "") { $Firmware = Join-Path $repo 'out\rig\OVMF-ci-launcher.fd' }
if (-not (Test-Path $Firmware)) { throw "missing firmware: $Firmware" }
if (-not (Test-Path $Bochs)) { throw "missing Bochs: $Bochs" }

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
"@ | Set-Content -Encoding ascii (Join-Path $OutDir 'icr.bochsrc')

Remove-Item (Join-Path $OutDir 'com1.out'),(Join-Path $OutDir 'com2.out'),
           (Join-Path $OutDir 'bochs.log'),(Join-Path $OutDir 'stdout.txt'),
           (Join-Path $OutDir 'stderr.txt') -ErrorAction SilentlyContinue
Remove-Item "$OutDir\OVMF.fd.lock" -ErrorAction SilentlyContinue

$sw = [Diagnostics.Stopwatch]::StartNew()
$p = Start-Process -FilePath $Bochs -ArgumentList '-q','-f',(Join-Path $OutDir 'icr.bochsrc') -PassThru `
    -RedirectStandardOutput (Join-Path $OutDir 'stdout.txt') `
    -RedirectStandardError  (Join-Path $OutDir 'stderr.txt')
$marker = $false
$deadline = (Get-Date).AddSeconds($TimeoutSec)
$com1 = Join-Path $OutDir 'com1.out'
while ((Get-Date) -lt $deadline) {
    Start-Sleep -Milliseconds 250
    if ([IO.File]::Exists($com1)) {
        try {
            # Bochs holds the serial file open; open it with a share mode that
            # permits the simultaneous write (Test-Path/Get-Content can report
            # a sharing violation as "not found" here).
            $fs = [IO.File]::Open($com1, [IO.FileMode]::Open, [IO.FileAccess]::Read,
                                  [IO.FileShare]::ReadWrite)
            $sr = New-Object IO.StreamReader($fs)
            $txt = $sr.ReadToEnd()
            $sr.Close(); $fs.Close()
            if ($txt -match 'guest workload done') { $marker = $true; break }
        } catch { }
    }
    if ($p.HasExited) { break }
}
if (-not $p.HasExited) { try { $p.Kill() } catch {} }
$sw.Stop()
Write-Host ("=== bochs exit={0} markerSeen={1} wall={2:N1}s ===" -f $p.ExitCode, $marker, $sw.Elapsed.TotalSeconds)

function Read-Shared([string]$Path) {
    if (-not [IO.File]::Exists($Path)) { return "" }
    $fs = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read,
                          [IO.FileShare]::ReadWrite)
    $sr = New-Object IO.StreamReader($fs)
    $t = $sr.ReadToEnd(); $sr.Close(); $fs.Close(); return $t
}

Write-Host "=== COM1 (launcher) tail ==="
$t1 = Read-Shared $com1
($t1 -split "`n" | Select-Object -Last 26) -join "`n"
Write-Host "=== COM2 (driver) tail ==="
$c2 = Join-Path $OutDir 'com2.out'
$t2 = Read-Shared $c2
($t2 -split "`n" | Select-Object -Last 34) -join "`n"
