# Bochs remote-debugger named-pipe client helpers.
# Each call: connect to \\.\pipe\bochsdbg, write ONE command (bare \n), read until
# the accumulated text contains at least 2 '<bochs:N>' prompts, disconnect.

$script:BochsPipeName = "bochsdbg"

function Connect-BochsDbg {
    param([int]$timeoutMs = 8000)
    $pipe = New-Object System.IO.Pipes.NamedPipeClientStream(".", $script:BochsPipeName, [System.IO.Pipes.PipeDirection]::InOut)
    try {
        $pipe.Connect($timeoutMs)
    } catch {
        $pipe.Dispose()
        throw "CONNECT_TIMEOUT"
    }
    return $pipe
}

function Send-BochsDbg {
    param(
        [Parameter(Mandatory=$true)][string]$Command,
        [int]$readWaitMs = 700,
        [int]$maxMs = 20000
    )
    $pipe = $null
    try {
        $pipe = Connect-BochsDbg
    } catch {
        return "__RUNNING__"
    }
    try {
        $bytes = [Text.Encoding]::ASCII.GetBytes($Command + "`n")
        $pipe.Write($bytes, 0, $bytes.Length)
        $pipe.Flush()
        $sb = New-Object System.Text.StringBuilder
        $sw = [Diagnostics.Stopwatch]::StartNew()
        while ($sw.ElapsedMilliseconds -lt $maxMs) {
            $buf = New-Object byte[] 65536
            $t = $pipe.ReadAsync($buf, 0, $buf.Length)
            if ($t.Wait($readWaitMs)) {
                $n = 0
                try { $n = $t.Result } catch { break }
                if ($n -le 0) { break }
                [void]$sb.Append([Text.Encoding]::ASCII.GetString($buf, 0, $n))
                if (([regex]::Matches($sb.ToString(), '<bochs:\d+>')).Count -ge 2) { break }
            } else {
                if (([regex]::Matches($sb.ToString(), '<bochs:\d+>')).Count -ge 2) { break }
            }
        }
        return $sb.ToString()
    } finally {
        $pipe.Dispose()
    }
}

# Send N identical/simple commands (one per line) and read until N+1 prompts.
function Send-BochsMulti {
    param(
        [Parameter(Mandatory=$true)][string[]]$Commands,
        [int]$readWaitMs = 700,
        [int]$maxMs = 60000
    )
    $pipe = $null
    try { $pipe = Connect-BochsDbg } catch { return "__RUNNING__" }
    try {
        $payload = ($Commands -join "`n") + "`n"
        $bytes = [Text.Encoding]::ASCII.GetBytes($payload)
        $pipe.Write($bytes, 0, $bytes.Length)
        $pipe.Flush()
        $sb = New-Object System.Text.StringBuilder
        $want = $Commands.Count + 1
        $sw = [Diagnostics.Stopwatch]::StartNew()
        while ($sw.ElapsedMilliseconds -lt $maxMs) {
            $buf = New-Object byte[] 65536
            $t = $pipe.ReadAsync($buf, 0, $buf.Length)
            if ($t.Wait($readWaitMs)) {
                $n = 0
                try { $n = $t.Result } catch { break }
                if ($n -le 0) { break }
                [void]$sb.Append([Text.Encoding]::ASCII.GetString($buf, 0, $n))
                if (([regex]::Matches($sb.ToString(), '<bochs:\d+>')).Count -ge $want) { break }
            } else {
                if (([regex]::Matches($sb.ToString(), '<bochs:\d+>')).Count -ge $want) { break }
            }
        }
        return $sb.ToString()
    } finally {
        $pipe.Dispose()
    }
}

# For 'c' (continue): send and do not wait for the stop, just disconnect.
function Continue-BochsDbg {
    param([int]$lingerMs = 300)
    $pipe = $null
    try { $pipe = Connect-BochsDbg } catch { return "__RUNNING__" }
    try {
        $bytes = [Text.Encoding]::ASCII.GetBytes("c`n")
        $pipe.Write($bytes, 0, $bytes.Length)
        $pipe.Flush()
        Start-Sleep -Milliseconds $lingerMs
        return "__CONTINUED__"
    } finally {
        $pipe.Dispose()
    }
}

# Strip the '<bochs:N> ' prompt markers and collapse blank lines.
function Clean-BochsText {
    param([string]$Text)
    if ($null -eq $Text) { return "" }
    $t = [regex]::Replace($Text, '<bochs:\d+>\s*', "`n")
    $lines = $t -split "`r?`n" | Where-Object { $_.Trim() -ne '' }
    return ($lines -join "`n")
}
