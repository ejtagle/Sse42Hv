# run_proof_sequence.ps1 -- run the four isolation proofs back-to-back.
#
#   x2    : the same OVMF 2-vCPU rig twice, concurrently
#   x3    : the same rig three times, concurrently
#   mixed : OVMF 2-vCPU + Clover 1-vCPU S3 at the same time (the real use case)
#   kd    : two WinPE/KD instances with two KD clients on two tag-derived pipes
#
# Each pool is queued with launch_when_free.ps1 so a busy host is waited out;
# within the sequence the previous pool has already released the host, so the
# next one starts immediately.  -NotBefore holds the start until the agreed
# window (used when another agent has reserved the host for us).
param(
  [string]$NotBefore = "",
  [int]$WaitMinutes = 40,
  [switch]$SkipKd,
  [switch]$SkipX3
)
$ErrorActionPreference = "Stop"
if ($NotBefore -ne "") {
    $t = [datetime]::Parse($NotBefore)
    $now = Get-Date
    if ($now -lt $t) {
        $secs = [int]($t - $now).TotalSeconds
        Write-Host ("holding until {0} ({1}s)" -f $t.ToString("HH:mm:ss"), $secs)
        Start-Sleep -Seconds $secs
    }
}
$wrap = Join-Path $PSScriptRoot "launch_when_free.ps1"
$steps = @(
    @{ name = "x2";    spec = "same_rig_x2.json";           workers = 2; pool = "par_pool_x2" },
    @{ name = "x3";    spec = "same_rig_x3.json";           workers = 3; pool = "par_pool_x3" },
    @{ name = "mixed"; spec = "mixed_ovmf_clover.json";     workers = 2; pool = "par_pool_mixed" },
    @{ name = "kd";    spec = "kd_x2.json";                 workers = 2; pool = "par_pool_kd" }
)
foreach ($s in $steps) {
    if ($s.name -eq "x3" -and $SkipX3) { continue }
    if ($s.name -eq "kd" -and $SkipKd) { continue }
    Write-Host ""
    Write-Host ("########## step {0} ({1}) ##########" -f $s.name, (Get-Date -Format "HH:mm:ss"))
    $spec = Join-Path $PSScriptRoot ("specs\" + $s.spec)
    & powershell -NoProfile -ExecutionPolicy Bypass -File $wrap -SpecFile $spec `
        -MaxWorkers $s.workers -PoolTag $s.pool -WaitMinutes $WaitMinutes
    # exit code 1 from a pool still means "the rig ran and reported a failure"
    Write-Host ("########## step {0} done rc={1} ##########" -f $s.name, $LASTEXITCODE)
}
Write-Host ("sequence finished at {0}" -f (Get-Date -Format "HH:mm:ss"))
