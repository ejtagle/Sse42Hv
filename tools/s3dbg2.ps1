# Remote-debugger session for the 2-CPU Clover S3 stall (nokaslr image).
#
#   -Master clover_dbg2.img  (harness cmdline: no_console_suspend nokaslr)
#   -Lb     lb_apfix4.bin
#
# Breaks twice at cpuhp_bringup_ap+0x57 (the "call wait_for_completion"), i.e.
# the exact instruction where the BSP blocks waiting for the AP to come online:
#   hit 1 = cold boot CPU1 bring-up, hit 2 = the post-resume bring-up.
# At hit 2 it dumps both CPUs (registers + a stack sample) so the AP's blocking
# instruction can be resolved with System.map / vmlinux.
param(
  [string]$Master = "clover_dbg2.img",
  [string]$Lb     = "lb_apfix4.bin",
  [string]$Tag    = "dbg5",
  [string]$Break  = "0xffffffff81088547",
  [int]$WaitSeconds = 400
)

$root  = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b     = Join-Path $root "bochstest"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg   = Join-Path $b "bc_dbgc.txt"
$img   = Join-Path $b "clover_dbgc.img"
$com1  = Join-Path $b "com1_dbgc.out"
$com2  = Join-Path $b "com2_dbgc.out"
$log   = Join-Path $b "bochs_dbgc.log"
$out   = Join-Path $b "run_dbg_$Tag.txt"
$env:BX_DBG_REMOTE = '1'
$env:BX_LOADFILE   = (Join-Path $b $Lb)

foreach ($f in @($com1, $com2, $log, $out)) { Remove-Item $f -ErrorAction SilentlyContinue }
Copy-Item (Join-Path $b $Master) $img -Force
Remove-Item "$img.lock" -ErrorAction SilentlyContinue

function Say([string]$s) { $s | Tee-Object -FilePath $out -Append | Write-Output }

$p = Start-Process -FilePath $bochs -ArgumentList @("-q", "-unlock", "-debugger", "-f", "`"$cfg`"") `
      -PassThru -NoNewWindow -RedirectStandardOutput (Join-Path $b "dbgc.stdout.txt") `
      -RedirectStandardError (Join-Path $b "dbgc.stderr.txt")
Say ("BOCHS_PID={0} cfg={1} lb={2} bp={3}" -f $p.Id, (Split-Path $cfg -Leaf), $Lb, $Break)

function Connect-Pipe {
  $pipe = New-Object System.IO.Pipes.NamedPipeClientStream(".", "bochsdbg", [System.IO.Pipes.PipeDirection]::InOut)
  $deadline = (Get-Date).AddSeconds(60)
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
    } else { Start-Sleep -Milliseconds 100 }
  }
  return $sb.ToString()
}

function Cmd([System.IO.Stream]$s, [string]$text, [int]$timeoutMs = 20000) {
  $bytes = [Text.Encoding]::ASCII.GetBytes($text + "`n")
  $s.Write($bytes, 0, $bytes.Length); $s.Flush()
  $r = Read-Until $s 1 $timeoutMs
  return ($r -replace "`r", '')
}

$pipe = Connect-Pipe
$pipe.ReadTimeout = 5000
Say "connected"
[void](Read-Until $pipe 1 20000)          # initial prompt

Say "--- " + (Cmd $pipe "lb $Break" 15000)
$swHit = [Diagnostics.Stopwatch]::StartNew()
Say "--- continue #1 (cold-boot bring-up)"
[void](Cmd $pipe "c" ($WaitSeconds * 1000))
Say ("hit1 after {0:N1}s" -f $swHit.Elapsed.TotalSeconds)
Say "--- continue #2 (post-resume bring-up; this is the stall)"
[void](Cmd $pipe "c" ($WaitSeconds * 1000))
Say ("hit2 after {0:N1}s total" -f $swHit.Elapsed.TotalSeconds)

Say "=== CPU0 (BSP):"
Say ((Cmd $pipe "r" 15000) -split "`n" | Select-Object -First 40 | Out-String)
Say "=== CPU1:"
Say ((Cmd $pipe "cpu 1" 15000))
$r1 = (Cmd $pipe "r" 15000)
Say ($r1 -split "`n" | Select-Object -First 40 | Out-String)
# stack sample of whichever CPU is selected (linear addresses, current CR3)
$rsp = ""
if ($r1 -match '(?m)^\s*RSP\s*[:=]\s*(0x)?([0-9A-Fa-f]{8,16})') { $rsp = "0x" + $Matches[2] }
elseif ($r1 -match 'RSP=([0-9A-Fa-f]{8,16})') { $rsp = "0x" + $Matches[1] }
Say "CPU1 RSP=$rsp"
if ($rsp -ne "") { Say ((Cmd $pipe "x /32gx $rsp" 20000) -split "`n" | Select-Object -First 36 | Out-String) }
Say "=== CPU0 stack:"
Say ((Cmd $pipe "cpu 0" 15000))
$r0 = (Cmd $pipe "r" 15000)
$rsp0 = ""
if ($r0 -match 'RSP=([0-9A-Fa-f]{8,16})') { $rsp0 = "0x" + $Matches[1] }
Say "CPU0 RSP=$rsp0"
if ($rsp0 -ne "") { Say ((Cmd $pipe "x /48gx $rsp0" 20000) -split "`n" | Select-Object -First 52 | Out-String) }

Say "--- continue #3 (10 s, see whether it ever gets past the wait)"
[void](Cmd $pipe "c" 10000)
Say "=== after continue #3:"
Say ((Cmd $pipe "r" 15000) -split "`n" | Select-Object -First 12 | Out-String)

$pipe.Dispose()
try { if (-not $p.HasExited) { $p.Kill() } } catch {}
Start-Sleep -Milliseconds 800
Say ("BOCHS_ALIVE_AT_END=" + (-not $p.HasExited))
