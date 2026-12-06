# OVMF regression with the VM86-feasibility build.  Private serial/log/NVRAM
# files; waits for Linux "Run /init" (com1) and stops early on panic.
param(
  [Parameter(Mandatory = $true)][string]$Tag,
  [string]$Load = "bochstest\lb_vm86fe_CU.bin",
  [int]$Seconds = 240
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$bochs = Join-Path $root "edkenv\Bochs\bochs\obj-release\bochs.exe"
$cfg   = Join-Path $root "bochstest\bc_vm86fe_ovmf.txt"
$com1  = Join-Path $root "bochstest\com1_vm86fe_ovmf.out"
$com2  = Join-Path $root "bochstest\com2_vm86fe_ovmf.out"
$log   = Join-Path $root "bochstest\bochs_vm86fe_ovmf.log"
$env:BX_LOADFILE = (Join-Path $root $Load)

Remove-Item $com1, $com2, $log -ErrorAction SilentlyContinue
$sw = [Diagnostics.Stopwatch]::StartNew()
$p = Start-Process -FilePath $bochs -ArgumentList @("-q", "-unlock", "-f", $cfg) `
  -PassThru -NoNewWindow `
  -RedirectStandardOutput (Join-Path $root "bochstest\run_vm86fe_ovmf.out") `
  -RedirectStandardError  (Join-Path $root "bochstest\run_vm86fe_ovmf.err")

$hit = $false
while ($sw.Elapsed.TotalSeconds -lt $Seconds -and -not $p.HasExited) {
  Start-Sleep -Milliseconds 1000
  if (Test-Path $com1) {
    $t = Get-Content $com1 -Raw -ErrorAction SilentlyContinue
    if ($t -and $t.Contains('Run /init')) { $hit = $true; break }
  }
}
if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force; Start-Sleep -Milliseconds 800 }

Copy-Item $com1 (Join-Path $root "bochstest\com1_vm86fe_ovmf_$Tag.out") -Force -ErrorAction SilentlyContinue
Copy-Item $com2 (Join-Path $root "bochstest\com2_vm86fe_ovmf_$Tag.out") -Force -ErrorAction SilentlyContinue
Copy-Item $log  (Join-Path $root "bochstest\bochs_vm86fe_ovmf_$Tag.log")  -Force -ErrorAction SilentlyContinue

function Cnt([string]$Path, [string]$Pattern) {
  if (-not (Test-Path $Path)) { return 0 }
  return @(Select-String -Path $Path -Pattern $Pattern -SimpleMatch -ErrorAction SilentlyContinue).Count
}
$c1 = Join-Path $root "bochstest\com1_vm86fe_ovmf_$Tag.out"
$c2 = Join-Path $root "bochstest\com2_vm86fe_ovmf_$Tag.out"
$lg = Join-Path $root "bochstest\bochs_vm86fe_ovmf_$Tag.log"
Write-Output ("=== OVMF {0}: {1:N1}s wall, Run /init={2}" -f $Tag, $sw.Elapsed.TotalSeconds, $hit)
foreach ($kv in @(
    @(@($c2, "KAT] PASS"), "com2 KAT PASS"),
    @(@($c2, "x2APIC self-test OK"), "com2 x2APIC self-test OK"),
    @(@($c2, "[Sse42Hv] S3 ARMED"), "com2 S3 ARMED"),
    @(@($c2, "VM-entry failure"), "com2 VM-entry failure"),
    @(@($c2, "thunk"), "com2 thunk"),
    @(@($c1, "Run /init"), "com1 Run /init"),
    @(@($c1, "panic"), "com1 panic"),
    @(@($lg, "check_CR0"), "log check_CR0"),
    @(@($lg, "resetting"), "log resetting"))) {
  "{0,-26} {1}" -f $kv[1], (Cnt $kv[0][0] $kv[0][1])
}
