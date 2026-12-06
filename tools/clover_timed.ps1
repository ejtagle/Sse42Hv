# Boot the Clover/BIOS chain and measure how long each milestone takes.
param([int]$Seconds = 180, [string]$Cfg = "bochstest\bc_clover_bios.txt", [string]$Load = "bochstest\lb_prod3.bin")

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$env:BX_LOADFILE = (Join-Path $root $Load)
$com1 = Join-Path $root "bochstest\com1_clover.out"
Remove-Item $com1 -ErrorAction SilentlyContinue

$sw = [Diagnostics.Stopwatch]::StartNew()
$p = Start-Process -FilePath "$root\edkenv\Bochs\bochs\obj-release\bochs.exe" `
    -ArgumentList @("-q", "-unlock", "-f", (Join-Path $root $Cfg)) -PassThru -NoNewWindow `
    -RedirectStandardOutput (Join-Path $root "bochstest\runCb.out.txt") `
    -RedirectStandardError (Join-Path $root "bochstest\runCb.err.txt")

$milestones = @{}
$want = [ordered]@{
    "SELFTEST entry"      = "SELFTEST] entry"
    "container loaded"    = "driver LoadImage"
    "driver StartImage"   = "driver StartImage"
    "kernel boot sched"   = "kernel boot scheduled"
    "kernel cmdline"      = "cmdline ->"
    "Decompressing"       = "Decompressing Linux"
    "Linux version"       = "Linux version"
    "Run /init"           = "Run /init"
}
while ($sw.Elapsed.TotalSeconds -lt $Seconds) {
    Start-Sleep -Seconds 2
    if (Test-Path $com1) {
        $t = Get-Content $com1 -Raw -ErrorAction SilentlyContinue
        foreach ($k in $want.Keys) {
            if (-not $milestones.ContainsKey($k) -and $t -and $t.Contains($want[$k])) {
                $milestones[$k] = [math]::Round($sw.Elapsed.TotalSeconds, 1)
            }
        }
    }
    if ($p.HasExited) { break }
}
if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force }
Write-Output ("wall time: " + [math]::Round($sw.Elapsed.TotalSeconds, 1) + "s")
foreach ($k in $want.Keys) {
    $v = if ($milestones.ContainsKey($k)) { "$($milestones[$k])s" } else { "MISSING" }
    Write-Output ("  {0,-20} {1}" -f $k, $v)
}
if (Test-Path $com1) {
    $lines = (Get-Content $com1 -Raw) -replace "`r", '' -split "`n" | Where-Object { $_.Trim() -ne '' }
    Write-Output ("com1 lines: " + $lines.Count)
    $lines | Select-Object -Last 6 | ForEach-Object { "  |" + $_.Substring(0, [Math]::Min(120, $_.Length)) }
}
