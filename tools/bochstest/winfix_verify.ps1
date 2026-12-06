# Run the OVMF and Clover rigs for one winfix tag and print one compact line
# from each summary.  Serialized on purpose: the two bochs instances share the
# host and the documented Clover/OVMF timing flakes get worse with contention.
param(
  [Parameter(Mandatory = $true)][string]$Tag,
  [int]$OvmfSeconds = 240,
  [int]$CloverSeconds = 260
)
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b = Join-Path $root "bochstest"
$lb = "lb_$Tag.bin"
if (-not (Test-Path (Join-Path $b $lb))) { throw "missing $lb" }
if (-not (Test-Path (Join-Path $b "Sse42HvDxe_$Tag.efi"))) { throw "missing Sse42HvDxe_$Tag.efi" }

$sw = [Diagnostics.Stopwatch]::StartNew()
& powershell -ExecutionPolicy Bypass -File (Join-Path $b "winfix_run.ps1") -Mode Ovmf -Tag $Tag -Lb $lb -Seconds $OvmfSeconds | Out-Null
$ovmfWall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
$sw.Restart()
& powershell -ExecutionPolicy Bypass -File (Join-Path $b "winfix_run.ps1") -Mode Clover -Tag $Tag -Lb $lb -Seconds $CloverSeconds | Out-Null
$cloverWall = [Math]::Round($sw.Elapsed.TotalSeconds, 1)

function F([string]$file, [string]$key) {
  if (-not (Test-Path $file)) { return "?" }
  $m = Select-String -Path $file -Pattern ("^" + [regex]::Escape($key) + "\s+(.*)$")
  if (-not $m) { return "?" }
  return $m[-1].Matches[0].Groups[1].Value.Trim()
}
$os = Join-Path $b "run_winfix_Ovmf_$Tag.summary.txt"
$cs = Join-Path $b "run_winfix_Clover_$Tag.summary.txt"
$r = [ordered]@{
  tag           = $Tag
  ovmfInit      = (F $os "com1 Run /init")
  ovmfKatPass   = (F $os "com2 KAT PASS")
  ovmfKatFail   = (F $os "com2 KAT FAIL")
  ovmfKatTotal  = (F $os "KAT total:")
  ovmfX2apic    = (F $os "com1 x2apic enabled")
  ovmfPhysX2    = (F $os "com1 physical x2apic")
  ovmfS3Armed   = (F $os "com2 S3 ARMED")
  ovmfType9     = (F $os "com2 2 type-9")
  ovmfVmentry   = (F $os "com2 VM-entry fail")
  ovmfReset     = (F $os "com2 reset request")
  ovmfPanic     = (F $os "com1 panic")
  ovmfWall      = $ovmfWall
  cloverInit    = (F $cs "com1 Run /init")
  cloverKatPass = (F $cs "com2 KAT PASS")
  cloverKatFail = (F $cs "com2 KAT FAIL")
  cloverS3Armed = (F $cs "com2 S3 ARMED")
  cloverCr0     = (F $cs "log check_CR0")
  cloverGate    = (F $cs "log gate invalid")
  cloverReset   = (F $cs "com2 reset request")
  cloverPanic   = (F $cs "com1 panic")
  clover2Cpu    = (F $cs "com1 1 node 2 CPUs")
  cloverWall    = $cloverWall
}
$r.GetEnumerator() | ForEach-Object { "  {0,-14} {1}" -f $_.Key, $_.Value }
