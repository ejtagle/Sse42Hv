# PRIVATE single-session Bochs debugger run for the S3 wake-chain work.
#
#   powershell -ExecutionPolicy Bypass -File bochstest\run_n_dbg.ps1 -Addr 0x83000
#
# Sets a physical breakpoint at the S3 wake vector, continues, and on the hit
# dumps registers, memory at the vector, a disassembly and a short single-step
# trace.  Everything it touches is a private "*_n*" file.
param(
  [string]$Addr = "0x83000",
  [string]$LoadFile = "bochstest\lb_n5.bin",
  [int]$WaitSeconds = 240
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b = Join-Path $root "bochstest"

$env:BX_DBG_REMOTE = '1'
$env:BX_LOADFILE = (Join-Path $root $LoadFile)
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg = Join-Path $b "bc_n_clover.txt"
$p = Start-Process -FilePath $bochs -ArgumentList @("-q", "-unlock", "-debugger", "-f", "`"$cfg`"") -PassThru -NoNewWindow `
    -RedirectStandardOutput (Join-Path $b "dbgn_n.out.txt") -RedirectStandardError (Join-Path $b "dbgn_n.err.txt")
Write-Output "BOCHS_PID=$($p.Id) bp=$Addr"

function Connect-Pipe {
  $pipe = New-Object System.IO.Pipes.NamedPipeClientStream(".", "bochsdbg", [System.IO.Pipes.PipeDirection]::InOut)
  $deadline = (Get-Date).AddSeconds(30)
  while ($true) {
    try { $pipe.Connect(2000); return $pipe } catch {
      if ((Get-Date) -gt $deadline) { throw "CONNECT_TIMEOUT" }
    }
  }
}

function Read-Until([System.IO.Stream]$s, [int]$wantPrompts, [int]$totalTimeoutMs) {
  $sb = New-Object System.Text.StringBuilder
  $buf = New-Object byte[] 65536
  $sw = [Diagnostics.Stopwatch]::StartNew()
  while ($sw.ElapsedMilliseconds -lt $totalTimeoutMs) {
    if ($s.DataAvailable) {
      $n = $s.Read($buf, 0, $buf.Length)
      if ($n -le 0) { break }
      [void]$sb.Append([Text.Encoding]::ASCII.GetString($buf, 0, $n))
      if (([regex]::Matches($sb.ToString(), '<bochs:\d+>')).Count -ge $wantPrompts) { break }
    } else {
      Start-Sleep -Milliseconds 50
    }
  }
  return $sb.ToString()
}

function Send-Cmd([System.IO.Stream]$s, [string]$cmd, [int]$ms) {
  $bytes = [Text.Encoding]::ASCII.GetBytes("$cmd`n")
  $s.Write($bytes, 0, $bytes.Length); $s.Flush()
  $t = Read-Until $s 1 $ms
  return (($t -replace "`r", '') -split "`n" | Where-Object { $_.Trim() -ne '' -and $_ -notmatch '^<bochs' })
}

$pipe = Connect-Pipe
$null = Read-Until $pipe 1 30000
Write-Output "connected"

$r = Send-Cmd $pipe "pb $Addr" 15000
Write-Output ("pb: " + ($r | Select-Object -First 1))

$null = Send-Cmd $pipe "c" 2000
Write-Output "continued; waiting for the S3 wake vector ..."
$t = Read-Until $pipe 1 ($WaitSeconds * 1000)
$lines = ($t -replace "`r", '') -split "`n" | Where-Object { $_.Trim() -ne '' }
Write-Output ("--- stop: " + (($lines | Select-Object -First 4) -join ' | '))

if (-not ($lines -match 'Breakpoint|breakpoint')) {
  Write-Output "NO BREAKPOINT HIT"
  $pipe.Dispose()
  if (-not $p.HasExited) { $p.Kill() }
  exit 1
}

Write-Output "=== registers ==="
(Send-Cmd $pipe "r" 15000) | Select-Object -First 26 | ForEach-Object { "|R| " + $_ }

Write-Output "=== memory at the vector (stub bytes) ==="
(Send-Cmd $pipe ("xp /32bx " + $Addr) 15000) | Select-Object -First 6 | ForEach-Object { "|X| " + $_ }

Write-Output "=== disassembly ==="
(Send-Cmd $pipe ("u /8 " + $Addr) 15000) | Select-Object -First 10 | ForEach-Object { "|U| " + $_ }

Write-Output "=== single-step 24 instructions ==="
(Send-Cmd $pipe "s 24" 20000) | Select-Object -First 30 | ForEach-Object { "|S| " + $_ }

Write-Output "=== registers after the steps ==="
(Send-Cmd $pipe "r" 15000) | Select-Object -First 14 | ForEach-Object { "|R2| " + $_ }

$pipe.Dispose()
if (-not $p.HasExited) { $p.Kill() }
Write-Output "done"
exit 0
