# thruput_markers.ps1 -- host-side timestamping of the driver's [THRU] markers.
#
# The driver cannot read a host clock: inside Bochs every rdtsc returns the
# EMULATED tick counter, which advances once per emulated instruction.  So the
# per-component HOST cost of the exit path is measured from outside the guest:
# this watcher tails the rig's COM2 capture and records the host wall time at
# which each "[THRU] ..." marker line arrives.  The interval between two
# markers is that phase's wall time (one serial line for the marker itself,
# which the "null" phase measures).
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File tools\thruput_markers.ps1 `
#       -Path bochstest\par\com2_thru1_bench.out -OutCsv tmp\thru1_markers.csv `
#       -TimeoutSec 600
param(
    [Parameter(Mandatory = $true)][string]$Path,
    [Parameter(Mandatory = $true)][string]$OutCsv,
    [int]$TimeoutSec = 600,
    [string]$StopPattern = 'STORMDONE',
    [int]$PollMs = 5
)

$ErrorActionPreference = "Stop"
$dir = Split-Path -Parent $OutCsv
if ($dir -and -not (Test-Path $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
if (Test-Path $OutCsv) { Remove-Item $OutCsv -Force }

$sw = [Diagnostics.Stopwatch]::StartNew()
$fs = $null
$sr = $null
$buf = ''
$rows = New-Object System.Collections.Generic.List[string]
$rows.Add("# host_ms`tmarker")
$done = $false

while (-not $done -and $sw.Elapsed.TotalSeconds -lt $TimeoutSec) {
    if ($null -eq $fs) {
        if (Test-Path $Path) {
            try {
                $fs = [System.IO.File]::Open($Path, [System.IO.FileMode]::Open,
                                             [System.IO.FileAccess]::Read,
                                             [System.IO.FileShare]::ReadWrite)
                $sr = New-Object System.IO.StreamReader($fs)
            } catch {
                $fs = $null
            }
        }
        if ($null -eq $fs) { Start-Sleep -Milliseconds 20; continue }
    }
    $chunk = $sr.ReadToEnd()
    if ($chunk) {
        $buf += $chunk
        while ($true) {
            $i = $buf.IndexOf("`n")
            if ($i -lt 0) { break }
            $line = $buf.Substring(0, $i)
            $buf = $buf.Substring($i + 1)
            if ($line -match '\[THRU\]') {
                $ms = [math]::Round($sw.Elapsed.TotalMilliseconds, 2)
                $rows.Add(("{0}`t{1}" -f $ms, $line.TrimEnd()))
                if ($line -match $StopPattern) { $done = $true; break }
            }
        }
    }
    Start-Sleep -Milliseconds $PollMs
}

$rows | Set-Content -Path $OutCsv -Encoding ascii
Write-Output ("markers: {0}  done={1}  elapsed_ms={2}  -> {3}" -f `
    ($rows.Count - 1), $done, [math]::Round($sw.Elapsed.TotalMilliseconds, 1), $OutCsv)
