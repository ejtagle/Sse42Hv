# Single-connection Bochs remote-debugger session:
#   pb <addr>; c; block until the breakpoint hits; dump state.
# Rationale: connect/disconnect per poll races the debugger's accept loop and
# leaves "c" undelivered (the machine then looks frozen at a stale RIP).
param(
    [string]$Addr = "0x3EB3FDC3",
    [string]$LoadFile = "bochstest\lb_s3f.bin",
    [int]$WaitSeconds = 420
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"

$env:BX_DBG_REMOTE = '1'
$env:BX_LOADFILE = (Join-Path $root $LoadFile)
$bochs = "$root\edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg = "$root\bochstest\bc_fast.txt"
$p = Start-Process -FilePath $bochs -ArgumentList @("-q", "-unlock", "-debugger", "-f", "`"$cfg`"") -PassThru -NoNewWindow `
    -RedirectStandardOutput "$root\bochstest\dbgS3b.out.txt" -RedirectStandardError "$root\bochstest\dbgS3b.err.txt"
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
            Start-Sleep -Milliseconds 100
        }
    }
    return $sb.ToString()
}

$pipe = Connect-Pipe
$pipe.ReadTimeout = 5000
Write-Output "connected"

# initial prompt
$t = Read-Until $pipe 1 20000
Write-Output ("initial: " + (($t -replace "`r", '') -split "`n" | Where-Object { $_ -match 'Next at|0x' } | Select-Object -First 2) -join ' ; ')

$cmd = [Text.Encoding]::ASCII.GetBytes("pb $Addr`n")
$pipe.Write($cmd, 0, $cmd.Length); $pipe.Flush()
$t = Read-Until $pipe 1 15000
Write-Output ("pb reply: " + (($t -replace "`r", '') -split "`n" | Where-Object { $_.Trim() -ne '' -and $_ -notmatch '<bochs' } | Select-Object -First 2) -join ' ; ')

$cmd = [Text.Encoding]::ASCII.GetBytes("c`n")
$pipe.Write($cmd, 0, $cmd.Length); $pipe.Flush()
Write-Output "continued; waiting for the breakpoint (this is the S3 resume) ..."

$t = Read-Until $pipe 1 ($WaitSeconds * 1000)
$clean = ($t -replace "`r", '')
$lines = $clean -split "`n" | Where-Object { $_.Trim() -ne '' }
Write-Output ("--- stopped after " + $lines.Count + " lines:")
$lines | Select-Object -First 14 | ForEach-Object { "|" + $_ }

if ($lines -match 'Breakpoint') {
    $cmd = [Text.Encoding]::ASCII.GetBytes("r`n")
    $pipe.Write($cmd, 0, $cmd.Length); $pipe.Flush()
    $r = Read-Until $pipe 1 15000
    (($r -replace "`r", '') -split "`n" | Select-Object -First 24) | ForEach-Object { "|R|" + $_ }
    $cmd = [Text.Encoding]::ASCII.GetBytes("u /10 $Addr`n")
    $pipe.Write($cmd, 0, $cmd.Length); $pipe.Flush()
    $u = Read-Until $pipe 1 15000
    (($u -replace "`r", '') -split "`n" | Select-Object -First 12) | ForEach-Object { "|U|" + $_ }
}

$pipe.Dispose()
Write-Output ("BOCHS_ALIVE=" + (-not $p.HasExited))
