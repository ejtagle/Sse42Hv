# v37 win-arm keyboard injector: types `set N`<Enter> into each guest's
# emulated keyboard on a fixed cadence.  The WinPE shell prints
# NUMBER_OF_PROCESSORS=<n> for it, which is how the CPU1 bring-up is proven
# from the guest's own output (the screenshot at the end of the arm).
#
# BX_KEYINJECT points at bochstest\par\key_<tag>.txt for every instance, so
# appending here is exactly "type this into that guest".
#
# -Tags is comma-separated because `powershell -File` cannot pass a string[].
param(
    [Parameter(Mandatory = $true)][string]$Tags,
    [int]$Seconds = 1800,
    [int]$StartAfterS = 300,
    [int]$EveryS = 15
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$par  = Join-Path $root "bochstest\par"
$tagList = @($Tags -split ',' | ForEach-Object { $_.Trim() } | Where-Object { $_ -ne "" })
$t0   = Get-Date
$deadline = $t0.AddSeconds($Seconds)

Start-Sleep -Seconds $StartAfterS
while ((Get-Date) -lt $deadline) {
    foreach ($t in $tagList) {
        $p = Join-Path $par ("key_{0}.txt" -f $t)
        if (Test-Path $p) {
            [System.IO.File]::AppendAllText($p, "set N`n")
        }
    }
    Start-Sleep -Seconds $EveryS
}
Write-Output ("keys: done after {0:N0}s for {1}" -f ((Get-Date) - $t0).TotalSeconds, ($tagList -join ','))
