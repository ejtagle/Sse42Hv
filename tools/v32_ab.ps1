# Windows A/B arms for v32 (A1+A2 vs pristine 329eaf8 baseline).
#
#   powershell -ExecutionPolicy Bypass -File tools\v32_ab.ps1 [-Arm a|b|both] [-Start N]
#
# Containers are FROZEN so both arms are exactly the tree under test:
#   lb_v32_ab_win.bin     = 329eaf8 + v32 A1/A2 driver   (fixed)
#   lb_v32_ab_basewin.bin = 329eaf8 driver, unmodified   (baseline)
# Both arms use the same media/recipe: bc_w_run_shell3.txt + winpe_usb4_ctl.img,
# BX_VGA_RGB 1280x800x32 @ 0xC0000000, 900 s budget, crash_detect.py verdict.
param(
    [ValidateSet("a", "b", "both")][string]$Arm = "a",
    [int]$Start = 2,
    [int]$Count = 2
)
$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$b    = Join-Path $root "bochstest"
$py   = "C:\Users\ejtagle\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe"

$busy = @(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'" -ErrorAction SilentlyContinue)
if ($busy.Count -gt 0) { throw "refusing to start: a bochs is running" }

$log = Join-Path $root "tmp\v32_ab.log"
"START arm=$Arm start=$Start count=$Count $(Get-Date -Format HH:mm:ss)" | Add-Content $log

function RunArm([string]$Prefix, [string]$Lb, [string]$Efi, [int]$First, [int]$N) {
    for ($i = $First; $i -lt ($First + $N); $i++) {
        $tag = "{0}{1}" -f $Prefix, $i
        # never start next to another bochs
        while (@(Get-CimInstance Win32_Process -Filter "Name='bochs.exe'" -ErrorAction SilentlyContinue).Count -gt 0) {
            Start-Sleep -Seconds 5
        }
        $sw = [Diagnostics.Stopwatch]::StartNew()
        & powershell -ExecutionPolicy Bypass -File (Join-Path $b "vga_cap_run.ps1") `
            -Tag $tag -Seconds 900 -Config "bc_w_run_shell3.txt" `
            -Img "winpe_usb4_ctl.img" -LoadFile $Lb `
            -Geom "1280x800x32,0xC0000000" -OutRoot "symbols\kd" 2>&1 | Out-Host
        $sw.Stop()
        $dir = Join-Path $root "symbols\kd\$tag"
        $verdict = "UNKNOWN"
        $meta = Get-ChildItem $dir -Filter "vgacap_*.meta.txt" -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($meta) {
            $v = Select-String -Path $meta.FullName -Pattern '^crash_verdict' -ErrorAction SilentlyContinue
            if ($v) { $verdict = ($v.Line -split '=')[1].Trim() }
        }
        ("=== {0} ({1}) wall {2:N1}s verdict={3}" -f $tag, $Efi, $sw.Elapsed.TotalSeconds, $verdict) | Tee-Object -Append $log
    }
}

if ($Arm -eq "a" -or $Arm -eq "both") {
    RunArm "v32a" "lb_v32_ab_win.bin" "fixed(A1+A2)" $Start $Count
}
if ($Arm -eq "b" -or $Arm -eq "both") {
    $bs = if ($Arm -eq "both") { 1 } else { $Start }
    RunArm "v32b" "lb_v32_ab_basewin.bin" "baseline(329eaf8)" $bs $Count
}
"DONE $(Get-Date -Format HH:mm:ss)" | Add-Content $log
