# Debugger walk of the post-S3 park of CPU1 (physical 0x82000).
#
# Single persistent Bochs remote-debugger connection (the per-poll reconnect
# pattern races the accept loop, see s3break2.ps1).  It sets a physical
# breakpoint at the park slot, runs the guest to the S3 wake, then watches
# CPU1: the stub disassembly, an optional breakpoint at the stub's failure
# halt, and a VMEXIT breakpoint on CPU1 so the first CPU1 VM exit after the
# park (the OS's INIT) is caught and dumped.
param(
  [string]$Lb = "lb_diag1.bin",
  [string]$Cfg = "bc_dbg_s3.txt",
  [string]$Master = "clover_dbg1.img",
  [int]$FirstWaitSeconds = 420,
  [int]$SecondWaitSeconds = 180
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$out = Join-Path $b "dbg_park.out.txt"
Set-Content -Path $out -Value "" -Encoding ASCII
function Say([string]$s) { $s | Add-Content -Path $out -Encoding ASCII; Write-Output $s }

# private copy of the master image (run_p does the same); never touch the shared one
Copy-Item (Join-Path $b $Master) (Join-Path $b "clover_p.img") -Force
Remove-Item (Join-Path $b "clover_p.img.lock") -ErrorAction SilentlyContinue
Remove-Item (Join-Path $b "com1_dbg.out"), (Join-Path $b "com2_dbg.out"), (Join-Path $b "bochs_dbg.log") -ErrorAction SilentlyContinue

$env:BX_DBG_REMOTE = "1"
$env:BX_LOADFILE = (Join-Path $b $Lb)
$p = Start-Process -FilePath $bochs -ArgumentList @("-q", "-unlock", "-debugger", "-f", "`"$(Join-Path $b $Cfg)`"") -PassThru -NoNewWindow `
      -RedirectStandardOutput (Join-Path $b "dbg_park.stdout.txt") -RedirectStandardError (Join-Path $b "dbg_park.stderr.txt")
Say "BOCHS_PID=$($p.Id) loadfile=$Lb"

function Connect-Pipe {
  $pipe = New-Object System.IO.Pipes.NamedPipeClientStream(".", "bochsdbg", [System.IO.Pipes.PipeDirection]::InOut)
  $deadline = (Get-Date).AddSeconds(40)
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
      Start-Sleep -Milliseconds 100
    }
  }
  return $sb.ToString()
}

function Cmd([string]$c, [int]$want, [int]$timeoutMs, [string]$tag) {
  $bytes = [Text.Encoding]::ASCII.GetBytes($c + "`n")
  $pipe.Write($bytes, 0, $bytes.Length); $pipe.Flush()
  $r = Read-Until $pipe $want $timeoutMs
  Say "--- [$tag] > $c"
  foreach ($ln in (($r -replace "`r", '') -split "`n")) {
    if ($ln.Trim() -ne '' -and $ln -notmatch '^<bochs:\d+>\s*$') { Say ("    " + $ln) }
  }
  return $r
}

$pipe = Connect-Pipe
$pipe.ReadTimeout = 5000
Say "connected"
[void](Read-Until $pipe 1 20000)
[void](Cmd 'pb 0x82000' 1 20000 'set bp')
$pipe.Dispose()

# continue without waiting for the prompt: the next stop is the breakpoint
$pipe = Connect-Pipe
$bytes = [Text.Encoding]::ASCII.GetBytes("c`n")
$pipe.Write($bytes, 0, $bytes.Length); $pipe.Flush()
Say "continued; waiting for the park slot breakpoint ..."
$sw = [Diagnostics.Stopwatch]::StartNew()
$r = Read-Until $pipe 1 ($FirstWaitSeconds * 1000)
$hit1 = ($r -match 'Caught')
Say ("first stop after $([int]$sw.Elapsed.TotalSeconds)s hit=$hit1")
foreach ($ln in (($r -replace "`r", '') -split "`n")) { if ($ln.Trim() -ne '') { Say ("  |" + $ln) } }

if ($hit1) {
  [void](Cmd 'r' 1 15000 'regs')
  [void](Cmd 'u /40 0x82000' 1 15000 'disasm park stub')
  [void](Cmd 'sreg' 1 15000 'sreg')
  # VMEXIT breakpoint on this (CPU1) so the next CPU1 VM exit is caught
  [void](Cmd 'vmexitbp' 1 15000 'vmexitbp')
  # continue and wait for the next stop: either the stub's failure halt (a
  # breakpoint we set from the disassembly below) or the first CPU1 VM exit.
  $pipe.Dispose()
  $pipe = Connect-Pipe
  $bytes = [Text.Encoding]::ASCII.GetBytes("c`n")
  $pipe.Write($bytes, 0, $bytes.Length); $pipe.Flush()
  Say "continued; waiting for CPU1's first VM exit after the park ..."
  $sw = [Diagnostics.Stopwatch]::StartNew()
  $r2 = Read-Until $pipe 1 ($SecondWaitSeconds * 1000)
  $hit2 = ($r2 -match 'Caught')
  Say ("second stop after $([int]$sw.Elapsed.TotalSeconds)s hit=$hit2")
  foreach ($ln in (($r2 -replace "`r", '') -split "`n")) { if ($ln.Trim() -ne '') { Say ("  |" + $ln) } }
  if ($hit2) {
    [void](Cmd 'r' 1 15000 'regs2')
    [void](Cmd 'sreg' 1 15000 'sreg2')
  }
}
$pipe.Dispose()
Say ("BOCHS_ALIVE=" + (-not $p.HasExited))
