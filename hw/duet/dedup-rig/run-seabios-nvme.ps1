# Sse42Hv NVMe rig: boot the DUET chain with the patch-0017 NVMe controller
# attached, let the firmware's NvmExpressDxe bind, and prove a read/write
# round-trip through the namespace - and prove the arm goes red without the
# device.
#
#   powershell -ExecutionPolicy Bypass -File hw\bochs\nvme\run-nvme.ps1 `
#       -BochsExe  G:\dsh-nvme\bochs17\bochs\obj-release\bochs.exe `
#       -Bios      G:\dsh-nvme\bochs17\bochs\bios\BIOS-bochs-latest `
#       -VgaBios   C:\...\tmp\roms\VGABIOS-lgpl-latest.bin `
#       -MenuEfi   out\ci-nvme-menu\Sse42HvBootMenu.efi `
#       -DriverEfi C:\...\Sse42HvDxe_prod.efi `
#       -WorkDir   C:\...\tmp\bochs-nvme\rig
#
# `-MenuEfi` must be an INSTALL_AUTOTEST build:
#   .github/scripts/build-bootmenu.ps1 -Defines SSE42HV_BOOTMENU_INSTALL_AUTOTEST=1
#
# `-Negative` runs the same image with BX_NVME unset; that run MUST fail to
# find a GPT disk.  Exit code 0 means the requested mode passed.

param(
    [Parameter(Mandatory = $true)][string]$BochsExe,
    [Parameter(Mandatory = $true)][string]$Bios,
    [Parameter(Mandatory = $true)][string]$VgaBios,
    [Parameter(Mandatory = $true)][string]$MenuEfi,
    [Parameter(Mandatory = $true)][string]$DriverEfi,
    [Parameter(Mandatory = $true)][string]$WorkDir,
    [int]$TimeoutSec = 300,
    [switch]$Negative,
    [switch]$KeepArtifacts
)

$ErrorActionPreference = "Stop"
$Repo = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..")).Path
$WorkDir = [System.IO.Path]::GetFullPath($WorkDir)
New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null

function Fail([string]$Message) {
    Write-Output ("NVME-RIG: FAIL - " + $Message)
    exit 1
}

function Need([string]$Text, [string]$Pattern, [string]$What) {
    if ($Text -notmatch $Pattern) {
        Fail ("missing " + $What + " (pattern '" + $Pattern + "')")
    }
}

foreach ($p in @($BochsExe, $Bios, $VgaBios, $MenuEfi, $DriverEfi)) {
    if (-not (Test-Path $p)) { Fail ("missing input: " + $p) }
}
if (((Get-Item $Bios).Length -ne 131072) -and ((Get-Item $Bios).Length -ne 262144)) {
    Fail "the BIOS must be 128 KiB rombios or 256 KiB SeaBIOS 1.16"
}
foreach ($tool in @("python")) {
    if (-not (Get-Command $tool -ErrorAction SilentlyContinue)) { Fail ("$tool is not on PATH") }
}

$boot = Join-Path $WorkDir "boot.img"
$target = Join-Path $WorkDir "target.img"
$com1 = Join-Path $WorkDir "com1.out"
$com2 = Join-Path $WorkDir "com2.out"
$modelLog = Join-Path $WorkDir "bochs.log"
$bochsrc = Join-Path $WorkDir "bochsrc.txt"
$beforeHash = $null

Write-Output "NVME-RIG: building the ATA boot image"
& python (Join-Path $Repo "hw\release\mk_bootusb.py") `
    --driver $DriverEfi --bootmenu $MenuEfi --out $boot | Out-Null
if ($LASTEXITCODE -ne 0) { Fail "mk_bootusb.py failed" }

if (-not $Negative) {
    Write-Output "NVME-RIG: building the GPT target"
    & python (Join-Path $Repo "hw\install\mkgptdisk.py") `
        --out $target --driver $DriverEfi --bootmenu $MenuEfi `
        --disk-mb 128 --esp-mb 100 --zero-stage1 | Out-Null
    if ($LASTEXITCODE -ne 0) { Fail "mkgptdisk.py failed" }

    # Make one ESP file differ from the source so InstallApply must WRITE and
    # then read it back.  Same size: the FAT chain is untouched.
    $orig = Join-Path $WorkDir "menu.orig"
    $bad = Join-Path $WorkDir "menu.bad"
    & python (Join-Path $Repo "hw\install\patch_espfile.py") `
        --image $target --path "EFI/BOOT/BOOTX64.EFI" --read-to $orig | Out-Null
    if ($LASTEXITCODE -ne 0) { Fail "could not read the target menu file" }
    & python -c ("import sys;p=sys.argv[1];b=bytearray(open(p,'rb').read());b[-1]^=0x5A;open(sys.argv[2],'wb').write(b)") $orig $bad
    if ($LASTEXITCODE -ne 0) { Fail "could not create the stale menu file" }
    & python (Join-Path $Repo "hw\install\patch_espfile.py") `
        --image $target --path "EFI/BOOT/BOOTX64.EFI" --replace-with $bad | Out-Null
    if ($LASTEXITCODE -ne 0) { Fail "could not patch the target menu file" }
    $beforeHash = (Get-FileHash $target -Algorithm SHA256).Hash
}

$bc = @"
megs: 1024
romimage: file="$Bios", address=0xfffc0000
vgaromimage: file="$VgaBios"
cpu: count=1, model=core2_penryn_t9600, ips=400000000, cpuid_freq=ips
display_library: nogui
vga: extension=vbe
fw_cfg: enabled=0
port_e9_hack: enabled=1
pci: enabled=1, chipset=i440fx
usb_uhci: enabled=0
usb_ohci: enabled=0
usb_ehci: enabled=0
ata0: enabled=1, ioaddr1=0x1f0, ioaddr2=0x3f0, irq=14
ata1: enabled=1, ioaddr1=0x170, ioaddr2=0x370, irq=15
ata0-master: type=disk, mode=flat, path="$boot"
ata0-slave: type=none
ata1-master: type=none
ata1-slave: type=none
boot: disk
com1: enabled=1, mode=file, dev="$com1"
com2: enabled=1, mode=file, dev="$com2"
log: "$modelLog"
panic: action=report
error: action=report
clock: sync=none, time0=local
"@
[IO.File]::WriteAllText($bochsrc, $bc, (New-Object Text.ASCIIEncoding))

foreach ($stale in @($com1, $com2, $modelLog, "$boot.lock", "$target.lock")) {
    Remove-Item $stale -Force -ErrorAction SilentlyContinue
}
if ($Negative) {
    Remove-Item Env:\BX_NVME -ErrorAction SilentlyContinue
    Remove-Item Env:\BX_NVME_IMG -ErrorAction SilentlyContinue
} else {
    $env:BX_NVME = "1"
    $env:BX_NVME_IMG = $target
}

$mode = "with the device"
if ($Negative) { $mode = "without the device" }
Write-Output ("NVME-RIG: running Bochs (" + $mode + ")")
$proc = Start-Process -FilePath $BochsExe -ArgumentList @("-q", "-f", $bochsrc) `
    -PassThru -NoNewWindow `
    -RedirectStandardOutput (Join-Path $WorkDir "stdout.txt") `
    -RedirectStandardError (Join-Path $WorkDir "stderr.txt")
$deadline = (Get-Date).AddSeconds($TimeoutSec)
$done = $false
# Bochs writes COM1 through a host file; a live read while it owns the file is
# not portable.  Wait for the measured wall time, stop Bochs, then read the
# captures.  A completed autotest halts the guest, so the extra wait is bounded.
$waitSec = $TimeoutSec
if ($Negative -and ($waitSec -gt 120)) { $waitSec = 120 }
$snap = Join-Path $WorkDir "com1.snap"
$elapsed = 0
while (($elapsed -lt $waitSec) -and (-not $proc.HasExited)) {
    Start-Sleep -Milliseconds 1000
    $elapsed++
    if (($elapsed % 5) -eq 0) {
        # Bochs owns the COM1 file; the snapshot is progress evidence only.
        # A failed copy under the sharing mode is normal and ignored.
        Copy-Item $com1 $snap -Force -ErrorAction SilentlyContinue
        if ((Test-Path $snap) -and ((Get-Content $snap -Raw -ErrorAction SilentlyContinue) -match "autotest done")) { break }
    }
}
if (-not $proc.HasExited) { Stop-Process -Id $proc.Id -Force }
Start-Sleep -Seconds 3
$source = if (Test-Path $com1) { $com1 } elseif (Test-Path $snap) { $snap } else { $null }
$comExists = $null -ne $source
$comSize = if ($comExists) { (Get-Item $source).Length } else { 0 }
Write-Output ("NVME-RIG: done=" + $done + " com1=" + $com1 + " exists=" + $comExists + " bytes=" + $comSize)
if (-not $comExists) { Fail "Bochs produced no COM1 output" }
$com = Get-Content $source -Raw
$log = if (Test-Path $modelLog) { Get-Content $modelLog -Raw } else { "" }

if ($Negative) {
    Need $com "SSE42HV-INSTALL: autotest begin mode=1" "the autotest start"
    Need $com "SSE42HV-INSTALL: autotest no installable disk" "the no-installable-disk verdict"
    if ($com -match "Path\s+:\s+PciRoot\(0x0\)/Pci\(0x4,0x0\)/NVMe") {
        Fail "the negative arm still saw an NVMe namespace"
    }
    if ($log -match "NVMe: (Identify Controller|Create I/O)") {
        Fail "the negative arm still bound the NVMe driver"
    }
    Write-Output "NVME-RIG: MUST-FAIL PASS - without BX_NVME the arm found no GPT disk and no NVMe marker"
    exit 0
}

# Positive arm.
Need $com "SSE42HV-INSTALL: autotest begin mode=1" "the autotest start"
Need $com "Path\s+:\s+PciRoot\(0x0\)/Pci\(0x4,0x0\)/NVMe\(0x1," "the NVMe device path"
Need $com "autotest install verified=1 stage1=1" "the install/read-back result"
Need $com "read-back verified" "the read-back detail"
Need $com "autotest after disk 1: .*verdict=healthy" "the post-install verdict"
Need $com "autotest done" "the autotest completion"
Need $com "INT13: DEDUP summary suppressed=2 exposed=0" "one BlockIo per medium (boot ATA disk and NVMe namespace both suppressed)"
Need $com "INT13: DEDUP disk 0x80 == native PCI" "the boot ATA disk matched structurally by its EDD path"
Need $com "INT13: DEDUP disk 0x81 == native media" "the NVMe namespace matched by media identity"
Need $com "block_handles=4" "two whole disks and two partitions, not a third whole-disk view"
if ($com -match "no native match") { Fail "a drive was left with no native match" }
if ($com -match "autotest scan disk 2") { Fail "the installer saw a third disk - the NVMe namespace is still published twice" }
if ($log -match "SQ1 tail|out of range") { Fail "the model logged an NVMe submission-queue overrun" }

Need $log "NVMe: Identify Controller \(4096 B\)" "the controller identify"
Need $log "NVMe: Identify Namespace 1" "the namespace identify"
Need $log "NVMe: Create I/O CQ qid=1" "the I/O CQ creation"
Need $log "NVMe: Create I/O SQ qid=1" "the I/O SQ creation"
Need $log "NVMe: Read lba=" "an NVMe read"
Need $log "NVMe: Write lba=.*reached the image" "an NVMe write"

$afterHash = (Get-FileHash $target -Algorithm SHA256).Hash
if ($afterHash -eq $beforeHash) { Fail "the backing image did not change" }

# The installed ESP must be the source menu and an installed stage 1.
$afterMenu = Join-Path $WorkDir "menu.after"
& python (Join-Path $Repo "hw\install\patch_espfile.py") `
    --image $target --path "EFI/BOOT/BOOTX64.EFI" --read-to $afterMenu | Out-Null
if ($LASTEXITCODE -ne 0) { Fail "could not read the installed menu file" }
if ((Get-FileHash $afterMenu).Hash -ne (Get-FileHash $MenuEfi).Hash) {
    Fail "the installed menu file is not the source menu"
}
$verify = (& python (Join-Path $Repo "hw\install\mkgptdisk.py") --verify $target --require installed | Out-String)
if ($LASTEXITCODE -ne 0) { Fail "mkgptdisk --verify failed" }
Need $verify '"stage1": "ours"' "an installed stage 1"
Need $verify '"problems": \[\]' "no structural problems"

Write-Output "NVME-RIG: PASS - driver bound, namespace enumerated, install wrote and verified, backing image re-read"
Write-Output ("  target before: " + $beforeHash)
Write-Output ("  target after : " + $afterHash)
Write-Output ("  com1         : " + $com1)
Write-Output ("  model log    : " + $modelLog)
if (-not $KeepArtifacts) {
    Write-Output "  (artifacts kept in WorkDir; delete the directory to reclaim them)"
}
exit 0
