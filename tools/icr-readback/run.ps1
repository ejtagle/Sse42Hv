# run.ps1 -- run one of the icr-readback boot images in Bochs.
#
#   .\run.ps1 -Bochs E:\...\bochs.exe -Image E:\...\icrtest.img -Out E:\...\run
#
# Writes <Out>\run.bochsrc, <Out>\stdout.txt (the guest's port-0xE9 text) and
# <Out>\bochs.log, waits for Bochs to quit, and prints the exit code.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Bochs,
    [Parameter(Mandatory = $true)][string]$Image,
    [Parameter(Mandatory = $true)][string]$Out,
    [string]$BiosRoot = 'C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\edkenv\Bochs\bochs\bios',
    [int]$Seconds = 180
)
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force $Out | Out-Null
$stdout = Join-Path $Out 'stdout.txt'
$log = Join-Path $Out 'bochs.log'
$cfg = Join-Path $Out 'run.bochsrc'
Remove-Item $stdout, $log, "$Image.lock" -ErrorAction SilentlyContinue

@"
megs: 128
romimage: file="$BiosRoot\BIOS-bochs-latest", options=fastboot
vgaromimage: file="$BiosRoot\VGABIOS-lgpl\VGABIOS-lgpl-latest.bin"
cpu: count=2, ips=1000000000, model=turion64_tyler
floppya: 1_44="$Image", status=inserted
boot: floppy
display_library: nogui
log: "$log"
port_e9_hack: enabled=1
panic: action=fatal
error: action=report
clock: sync=none, time0=local
"@ | Set-Content -Encoding ascii $cfg

$p = Start-Process -FilePath $Bochs -ArgumentList '-q', '-f', $cfg -PassThru `
        -RedirectStandardOutput $stdout -RedirectStandardError (Join-Path $Out 'stderr.txt')
if (-not $p.WaitForExit($Seconds * 1000)) {
    try { $p.Kill() } catch {}
    throw "bochs did not quit within $Seconds s (image lock left behind?)"
}
Write-Host "bochs exit=$($p.ExitCode)  stdout=$stdout  log=$log"
