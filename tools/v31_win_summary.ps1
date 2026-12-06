# Summarise one V31 Windows (non-KD) rig run from its settled-frame capture.
#
#   powershell -ExecutionPolicy Bypass -File tools\v31_win_summary.ps1 -Tag v31w1
#
# Reports: wall/stop/exit from the vgacap meta, frame cadence, whether the
# campaign's 0xD1/CI.dll BSOD frame (raw sha256 A0A90532...) reappears, the
# hypervisor-side KAT total and the C-1 firmware-gate line from COM2.
param(
    [Parameter(Mandatory = $true)][string]$Tag
)

$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
$out  = Join-Path $root "symbols\kd\$Tag"
$meta = Join-Path $b "vgacap_$Tag.meta.txt"
$csv  = Join-Path $out "frames_$Tag.csv"
$com2 = Join-Path $b "com2_w_$Tag.out"
$com1 = Join-Path $b "com1_w_$Tag.out"
$dl   = Join-Path $b "bochs_w_$Tag.log"

$BSOD_RAW = "A0A9053212B43B4606FB78EE385105235786C83660C3F85857EBDBEBFDFED091"

"=== v31 Windows run $Tag ==="
if (Test-Path $meta) {
    Get-Content $meta | Where-Object { $_ -match '^(tag|startedAt|endedAt|wall_s|exit|stopReason|budget_s|frames|writes|lastWriteAt_s|lastWriteAge_s|geom|expected_bytes|loadfile|loadfile_sha256|firmware_sha256|image_sha256|com1_bytes|com2_bytes) ' } |
        ForEach-Object { "  $_" }
} else { "  (no meta at $meta)" }

$frames = @()
if (Test-Path $csv) { $frames = @(Import-Csv $csv) }
"  frame_rows                 : $($frames.Count)"
if ($frames.Count -gt 0) {
    $last = $frames[-1]
    "  first_frame_s              : $($frames[0].wall_s)"
    "  last_frame_s               : $($last.wall_s)"
    $bsod = @($frames | Where-Object { $_.raw_sha256 -eq $BSOD_RAW })
    "  campaign_BSOD_frames       : $($bsod.Count)"
    if ($bsod.Count -gt 0) {
        "  campaign_BSOD_at_s         : $($bsod[0].wall_s)"
        "  campaign_BSOD_png          : $($bsod[0].png_file)"
    }
    $near = @($frames | Where-Object { $_.png_sha256 -in @("30987", "EE53853C9BB2B02C52EDD6E777DC38777B989D221F014534105FB78447488622") })
    "  known_0xD1_png_frames      : $($near.Count)"
    if ($frames.Count -ge 2) {
        "  last_two_raw_equal         : $($frames[-1].raw_sha256 -eq $frames[-2].raw_sha256)"
    }
}

function Cnt([string]$Path, [string]$Pattern) {
    if (-not (Test-Path $Path)) { return 0 }
    return @(Select-String -Path $Path -Pattern $Pattern -SimpleMatch -ErrorAction SilentlyContinue).Count
}

"  -- hypervisor COM2 --"
$kat = (Select-String -Path $com2 -Pattern 'KAT\] === Summary: (\d+) passed, (\d+) failed' -ErrorAction SilentlyContinue |
        Select-Object -Last 1)
if ($kat -and $kat.Line -match 'Summary: (\d+) passed, (\d+) failed') {
    "  KAT                        : $($Matches[1])/$($Matches[2])"
}
"  runtime_map_compat_lines   : $(Cnt $com2 'runtime-map compat')"
Select-String -Path $com2 -Pattern 'runtime-map compat' -ErrorAction SilentlyContinue |
    Select-Object -First 4 | ForEach-Object { "    " + ($_.Line -replace "\r", "") }
"  BS_table_saved             : $(Cnt $com2 'boot-services table at')"
"  BS_table_restored          : $(Cnt $com2 'boot-services table restored')"
"  VM_entry_fail              : $(Cnt $com2 'VM-entry failure:')"
"  triple_fault               : $(Cnt $com2 'GUEST TRIPLE FAULT')"
"  int_queue_full             : $(Cnt $com2 'interrupt queue full')"
"  WRMSR_rejected             : $(Cnt $com2 'the CPU rejected the write')"
"  S3_ARMED                   : $(Cnt $com2 '[Sse42Hv] S3 ARMED')"
$ex = Select-String -Path $com2 -Pattern 'exits=(\d+)' -AllMatches -ErrorAction SilentlyContinue
if ($ex) {
    $nums = @(); foreach ($m in $ex.Matches) { foreach ($mm in $m.Matches) { $nums += [int]$mm.Groups[1].Value } }
    if ($nums.Count -gt 0) { "  max_exits                  : $(($nums | Measure-Object -Maximum).Maximum)" }
}
"  com1_bytes                 : $(if (Test-Path $com1) { (Get-Item $com1).Length } else { 0 })"
"  com2_bytes                 : $(if (Test-Path $com2) { (Get-Item $com2).Length } else { 0 })"
"  log_resets                 : $(Cnt $dl 'resetting')"
