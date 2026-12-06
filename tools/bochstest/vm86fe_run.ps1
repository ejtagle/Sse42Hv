# Run the Clover/SeaBIOS chain for a bounded wall time and summarize the
# VM86-entry evidence.  Private files only; never touches the shared run logs.
param(
  [Parameter(Mandatory = $true)][string]$Tag,
  [int]$Seconds = 35,
  [string]$Load = ""
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg = Join-Path $root "bochstest\bc_vm86fe.txt"
$com1 = Join-Path $root "bochstest\com1_vm86fe.out"
$com2 = Join-Path $root "bochstest\com2_vm86fe.out"
$log  = Join-Path $root "bochstest\bochs_vm86fe.log"

if ($Load -eq "") { $Load = "bochstest\lb_vm86fe_$Tag.bin" }
$env:BX_LOADFILE = Join-Path $root $Load

Remove-Item $com1, $com2, $log -ErrorAction SilentlyContinue
$sw = [Diagnostics.Stopwatch]::StartNew()
$p = Start-Process -FilePath $bochs `
  -ArgumentList @("-q", "-unlock", "-f", $cfg) -PassThru -NoNewWindow `
  -RedirectStandardOutput (Join-Path $root "bochstest\run_vm86fe_$Tag.out") `
  -RedirectStandardError  (Join-Path $root "bochstest\run_vm86fe_$Tag.err")
while ($sw.Elapsed.TotalSeconds -lt $Seconds -and -not $p.HasExited) {
  Start-Sleep -Milliseconds 500
}
if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force; Start-Sleep -Milliseconds 800 }

Copy-Item $com2 (Join-Path $root "bochstest\com2_vm86fe_$Tag.out") -Force -ErrorAction SilentlyContinue
Copy-Item $com1 (Join-Path $root "bochstest\com1_vm86fe_$Tag.out") -Force -ErrorAction SilentlyContinue
Copy-Item $log  (Join-Path $root "bochstest\bochs_vm86fe_$Tag.log")  -Force -ErrorAction SilentlyContinue

function Count-Hits([string]$Path, [string]$Pattern) {
  if (-not (Test-Path $Path)) { return 0 }
  return @(Select-String -Path $Path -Pattern $Pattern -SimpleMatch:$false -ErrorAction SilentlyContinue).Count
}

$c2 = Join-Path $root "bochstest\com2_vm86fe_$Tag.out"
$c1 = Join-Path $root "bochstest\com1_vm86fe_$Tag.out"
$lg = Join-Path $root "bochstest\bochs_vm86fe_$Tag.log"

Write-Output ("=== {0}: {1:N1}s wall, com2={2} B, com1={3} B, log={4} B" -f `
  $Tag, $sw.Elapsed.TotalSeconds, `
  (Get-Item $c2 -ErrorAction SilentlyContinue).Length, `
  (Get-Item $c1 -ErrorAction SilentlyContinue).Length, `
  (Get-Item $lg -ErrorAction SilentlyContinue).Length)
$markers = [ordered]@{
  "com2 VM-entry failure"      = @($c2, "VM-entry failure:")
  "com2 thunk->VM86 entry"     = @($c2, "thunk: CR0.PE=0 -> VM86 entry")
  "com2 VMWRITE 0x2806 fail"   = @($c2, "VMWRITE field=0x2806")
  "com2 SELFTEST entry"        = @($c2, "[SELFTEST] entry")
  "com1 KAT PASS"              = @($c1, "KAT] PASS")
  "log VMENTER FAIL:"          = @($lg, "VMENTER FAIL:")
  "log VMENTER: PDPTR"         = @($lg, "Guest State PDPTRs Checks Failed")
  "log VMEXIT guest checks"    = @($lg, "VMEXIT: Guest State Checks Failed")
  "log MSR load error"         = @($lg, "Error when loading guest MSR")
  "log check_CR0"              = @($lg, "check_CR0")
  "log resetting"              = @($lg, "resetting")
}
foreach ($k in $markers.Keys) {
  "{0,-28} {1}" -f $k, (Count-Hits $markers[$k][0] $markers[$k][1])
}
Write-Output "-- last VM-entry failure line:"
Select-String -Path $c2 -Pattern 'VM-entry failure:' -ErrorAction SilentlyContinue |
  Select-Object -Last 1 | ForEach-Object { "   " + $_.Line.Trim() }
Write-Output "-- last VMENTER line:"
Select-String -Path $lg -Pattern 'VMENTER' -ErrorAction SilentlyContinue |
  Select-Object -Last 1 | ForEach-Object { "   " + $_.Line.Trim() }
