# build-image.ps1 -- make a 1.44 MiB floppy image: boot sector at LBA 0,
# stage 2 starting at LBA 1.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Boot,
    [Parameter(Mandatory = $true)][string]$Stage2,
    [Parameter(Mandatory = $true)][string]$Out
)
$ErrorActionPreference = 'Stop'
$bootBytes = [IO.File]::ReadAllBytes($Boot)
if ($bootBytes.Length -ne 512) { throw "boot sector is $($bootBytes.Length) bytes, expected 512" }
$stage = [IO.File]::ReadAllBytes($Stage2)
if ($stage.Length -gt (16 * 512)) { throw "stage 2 is $($stage.Length) bytes, the loader reads 16 sectors" }
$img = New-Object byte[] (1474560)
[Array]::Copy($bootBytes, 0, $img, 0, 512)
[Array]::Copy($stage, 0, $img, 512, $stage.Length)
[IO.File]::WriteAllBytes($Out, $img)
Write-Host "wrote $Out ($($stage.Length) bytes of stage 2 at LBA 1)"
