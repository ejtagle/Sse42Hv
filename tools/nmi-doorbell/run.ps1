# run.ps1 -- assemble tools/nmi-doorbell/nmi.asm and run it in the local
# SVM Bochs with 2 CPUs.  Evidence goes to $Scratch\run\$Name and
# $Scratch\evidence\$Name.txt.
[CmdletBinding()]
param(
    [string]$Name = 'main',
    [string[]]$Defines = @(),
    [string]$Scratch = 'E:\nmi-doorbell',
    [int]$TimeoutSec = 120
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$nasm = Join-Path $Scratch 'nasm.exe'
$bios = 'C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\edkenv\Bochs\bochs\bios'
$bochs = 'E:\icr-readback\bochs-svm\bochs-svm.exe'

New-Item -ItemType Directory -Force (Join-Path $Scratch 'img'),(Join-Path $Scratch 'run'),(Join-Path $Scratch 'evidence') | Out-Null

$bin = Join-Path $Scratch "img\nmi-$Name.bin"
$imgPath = Join-Path $Scratch "img\nmi-$Name.img"
$argsList = @('-f','bin','-o',$bin,(Join-Path $repo 'tools\nmi-doorbell\nmi.asm'),
              '-l',(Join-Path $Scratch "src\nmi-$Name.lst"))
foreach ($def in $Defines) { $argsList += "-D$def" }
& $nasm @argsList
if ($LASTEXITCODE -ne 0) { throw "nasm failed for $Name" }

$boot = [IO.File]::ReadAllBytes((Join-Path $Scratch 'img\boot.bin'))
$stage = [IO.File]::ReadAllBytes($bin)
if ($stage.Length -gt 8192) { throw "stage 2 too big: $($stage.Length)" }
$img = New-Object byte[] 1474560
[Array]::Copy($boot, 0, $img, 0, 512)
[Array]::Copy($stage, 0, $img, 512, $stage.Length)
[IO.File]::WriteAllBytes($imgPath, $img)
Remove-Item "$imgPath.lock" -ErrorAction SilentlyContinue

$out = Join-Path $Scratch "run\$Name"
New-Item -ItemType Directory -Force $out | Out-Null
Remove-Item (Join-Path $out 'stdout.txt'),(Join-Path $out 'stderr.txt'),(Join-Path $out 'bochs.log') -ErrorAction SilentlyContinue
@"
megs: 128
romimage: file="$bios\BIOS-bochs-latest", options=fastboot
vgaromimage: file="$bios\VGABIOS-lgpl\VGABIOS-lgpl-latest.bin"
cpu: count=2, ips=1000000000, model=turion64_tyler
floppya: 1_44="$imgPath", status=inserted
boot: floppy
display_library: nogui
log: "$out\bochs.log"
port_e9_hack: enabled=1
panic: action=fatal
error: action=report
clock: sync=none, time0=local
"@ | Set-Content -Encoding ascii (Join-Path $out 'run.bochsrc')

$sw = [Diagnostics.Stopwatch]::StartNew()
$p = Start-Process -FilePath $bochs -ArgumentList '-q','-f',(Join-Path $out 'run.bochsrc') -PassThru `
    -RedirectStandardOutput (Join-Path $out 'stdout.txt') -RedirectStandardError (Join-Path $out 'stderr.txt')
if (-not $p.WaitForExit($TimeoutSec * 1000)) {
    try { $p.Kill() } catch {}
    $sw.Stop()
    Write-Host ("TIMEOUT {0} after {1:N1}s" -f $Name, $sw.Elapsed.TotalSeconds)
} else {
    $sw.Stop()
    Write-Host ("=== {0}: wall {1:N2}s exit {2} ===" -f $Name, $sw.Elapsed.TotalSeconds, $p.ExitCode)
}
Get-Content (Join-Path $out 'stdout.txt') | Select-Object -Skip 6
