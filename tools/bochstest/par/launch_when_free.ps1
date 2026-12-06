# launch_when_free.ps1 -- queue a pool until the host is quiet, then run it.
#
# The parallel rig must not start next to another agent's bochs or a build, so
# this wrapper retries launch_par.ps1 until its preflight passes.  It gives up
# on a real error (bad spec, duplicate tag, ...) immediately and only waits on
# the two busy conditions.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\par\launch_when_free.ps1 `
#       -SpecFile bochstest\par\specs\same_rig_x2.json -MaxWorkers 2 -WaitMinutes 20
param(
  [Parameter(Mandatory = $true)][string]$SpecFile,
  [int]$MaxWorkers = 2,
  [string]$PoolTag = "",
  [int]$WaitMinutes = 20,
  [switch]$Force
)
$ErrorActionPreference = "Stop"
$launcher = Join-Path $PSScriptRoot "launch_par.ps1"
$deadline = (Get-Date).AddMinutes($WaitMinutes)
$attempt = 0
while ((Get-Date) -lt $deadline) {
    $attempt++
    $la = @("-NoProfile", "-ExecutionPolicy", "Bypass", "-File", $launcher,
              "-SpecFile", $SpecFile, "-MaxWorkers", "$MaxWorkers")
    if ($PoolTag -ne "") { $la += @("-PoolTag", $PoolTag) }
    if ($Force) { $la += "-Force" }
    # the child reports "refusing to start" on stderr; with EAP=Stop that would
    # abort this wrapper instead of letting it retry
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    $out = & powershell @la 2>&1
    $rc = $LASTEXITCODE
    $ErrorActionPreference = $prevEap
    if ($rc -eq 0) { $out | ForEach-Object { $_ }; exit 0 }
    $text = ($out -join "`n")
    if ($text -match 'bochs already running|a build is running|foreign bochs|refusing to start a pool') {
        Write-Host ("[{0}] host busy (attempt {1}); waiting..." -f (Get-Date -Format 'HH:mm:ss'), $attempt)
        Start-Sleep -Seconds 3
        continue
    }
    $out | ForEach-Object { $_ }
    exit $rc
}
Write-Host ("gave up after {0} attempt(s): the host never became quiet" -f $attempt)
exit 1
