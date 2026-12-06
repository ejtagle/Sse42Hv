# v37 lever round: build every profile the levers need and repack the rig
# containers, so the measurement window is one command.
#
#   powershell -ExecutionPolicy Bypass -File tools\v37_build_levers.ps1
#
# Refuses to run while a bochs instance is up (the build script already does);
# the caller is responsible for a quiet host during the storm/arm phases.
param(
    [string[]]$Profiles = @("prod", "lin", "diag", "s3test", "x2", "bench", "benchdiag"),
    [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$boch = Join-Path $root "bochstest"
$par  = Join-Path $boch "par"

# profile -> (container base, container name)
$map = @{
    "prod"      = @("par\lb_v36_win.bin",  "par\lb_v37_win.bin")
    "lin"       = @("par\lb_v36_lin.bin",  "par\lb_v37_lin.bin")
    "diag"      = @("par\lb_v36_kat.bin",  "par\lb_v37_kat.bin")
    "s3test"    = @("par\lb_v36_s3.bin",   "par\lb_v37_s3.bin")
    "x2"        = @("par\lb_v36_x2.bin",   "par\lb_v37_x2.bin")
    "bench"     = @("par\lb_v36_lin.bin",  "par\lb_v37_bench.bin")
    "benchdiag" = @("par\lb_v36_lin.bin",  "par\lb_v37_benchdiag.bin")
}

if (-not $SkipBuild) {
    foreach ($p in $Profiles) {
        Write-Output "=== build $p ==="
        powershell -ExecutionPolicy Bypass -File (Join-Path $root "tools\build_v37.ps1") -Profile $p
        if ($LASTEXITCODE -ne 0) { throw "build failed: $p" }
    }
}

foreach ($p in $Profiles) {
    $src = Join-Path $boch $map[$p][0]
    $dst = Join-Path $boch $map[$p][1]
    $efi = Join-Path $boch ("Sse42HvDxe_v37{0}.efi" -f $p)
    if (-not (Test-Path $efi)) { throw "missing efi for $p : $efi" }
    python (Join-Path $root "tools\repack_container.py") $src $efi $dst | Select-String -Pattern 'wrote'
    $h = (Get-FileHash $dst -Algorithm SHA256).Hash
    $e = (Get-FileHash $efi -Algorithm SHA256).Hash
    Write-Output ("  {0,-11} efi={1} container={2}" -f $p, $e, $h)
}
Write-Output "containers ready"
