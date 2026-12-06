# unit_config_test.ps1 -- no Bochs: proves every writable path in a generated
# config is tag-derived, for all three rig families.
. (Join-Path $PSScriptRoot "par_common.ps1")
Initialize-ParDirs
$bad = 0
function T([string]$name, [bool]$ok, [string]$detail) {
    $s = if ($ok) { "PASS" } else { "FAIL" }
    Write-Host ("  [{0}] {1,-40} {2}" -f $s, $name, $detail)
    if (-not $ok) { $script:bad++ }
}

# A generated config may mention bochstest\ only for the explicitly allowed
# READ-ONLY inputs; every writable path must be under bochstest\par\.
function Test-NoSharedWritable([string]$text, [string[]]$allowed) {
    foreach ($m in [regex]::Matches($text, '=\s*"([^"]*)"')) {
        $p = $m.Groups[1].Value
        if ($p -notmatch '(?i)[\\/]bochstest[\\/]') { continue }
        if ($p -match '(?i)[\\/]bochstest[\\/]par[\\/]') { continue }
        if ($allowed -contains $p) { continue }
        Write-Host ("       shared writable-looking path: {0}" -f $p)
        return $false
    }
    return $true
}

# ---- OVMF (no disk) -------------------------------------------------------
$p = Get-ParPaths "ut_ovmf"
Write-ParConfig -BaseConfig (Join-Path $script:ParBoch "bc_master_ovmf.txt") -OutConfig $p.cfg `
    -Paths $p -RomImage $p.ovmf -FlashImage $p.flash -Com1Mode "file" | Out-Null
$txt = Get-Content $p.cfg -Raw
T "ovmf config written" (Test-Path $p.cfg) $p.cfg
T "ovmf romimage is private" ($txt -match [regex]::Escape('file="' + $p.ovmf + '"')) "OVMF_ut_ovmf.fd"
T "ovmf flash is private" ($txt -match [regex]::Escape('flash_data="' + $p.flash + '"')) "flash_ut_ovmf.fd"
T "ovmf com1 is private" ($txt -match [regex]::Escape('dev="' + $p.com1 + '"')) "com1_ut_ovmf.out"
T "ovmf com2 is private" ($txt -match [regex]::Escape('dev="' + $p.com2 + '"')) "com2_ut_ovmf.out"
T "ovmf log is private" ($txt -match [regex]::Escape('log: "' + $p.log + '"')) "bochs_ut_ovmf.log"
T "ovmf cpu count kept" ($txt -match '(?m)^cpu: count=2') "count=2"
T "ovmf no shared writable path" (Test-NoSharedWritable $txt @()) "clean"

# ---- Clover / S3 with a volatile disk ------------------------------------
$p2 = Get-ParPaths "ut_clover"
$img = Join-Path $script:ParBoch "clover_n_s3_master.img"
Write-ParConfig -BaseConfig (Join-Path $script:ParBoch "bc_master_s3.txt") -OutConfig $p2.cfg `
    -Paths $p2 -DiskImage $img -DiskMode "volatile" -Com1Mode "file" | Out-Null
$txt2 = Get-Content $p2.cfg -Raw
T "clover config written" (Test-Path $p2.cfg) $p2.cfg
T "clover disk path is the read-only master" ($txt2 -match [regex]::Escape('path="' + $img + '"')) "clover_n_s3_master.img"
T "clover disk mode is volatile" ($txt2 -match '(?m)^ata0-master:.*mode=volatile') "mode=volatile"
T "clover journal is tag-derived" ($txt2 -match [regex]::Escape('journal="' + $p2.journal + '"')) "vol_ut_clover.XXXXXX"
T "clover does not copy the image" (-not ($txt2 -match [regex]::Escape("clover_ut_clover.img"))) "no copy"
T "clover com2/log private" (($txt2 -match [regex]::Escape('dev="' + $p2.com2 + '"')) -and ($txt2 -match [regex]::Escape('log: "' + $p2.log + '"'))) "private"
T "clover no shared writable path" (Test-NoSharedWritable $txt2 @($img)) "clean"

# ---- WinPE / KD pipe ------------------------------------------------------
$p3 = Get-ParPaths "ut_winpe"
Write-ParConfig -BaseConfig (Join-Path $script:ParBoch "bc_w_kdpipe.txt") -OutConfig $p3.cfg `
    -Paths $p3 -RomImage $p3.ovmf -FlashImage $p3.flash `
    -DiskImage (Join-Path $script:ParBoch "winpe_usb4.img") -DiskMode "volatile" -Com1Mode "pipe" | Out-Null
$txt3 = Get-Content $p3.cfg -Raw
T "winpe config written" (Test-Path $p3.cfg) $p3.cfg
T "winpe com1 is the tag pipe" ($txt3 -match [regex]::Escape('mode=pipe-server, dev="' + $p3.pipe + '"')) $p3.pipe
T "winpe pipe is not the shared name" (-not ($txt3 -match [regex]::Escape('dev="\\.\pipe\kdcom1"'))) "tag-specific"
T "winpe disk is volatile on the master" (($txt3 -match '(?m)^ata0-master:.*mode=volatile') -and ($txt3 -match [regex]::Escape('path="' + (Join-Path $script:ParBoch "winpe_usb4.img") + '"'))) "volatile"
T "winpe journal is tag-derived" ($txt3 -match [regex]::Escape('journal="' + $p3.journal + '"')) "vol_ut_winpe.XXXXXX"
T "winpe no shared writable path" (Test-NoSharedWritable $txt3 @((Join-Path $script:ParBoch "winpe_usb4.img"))) "clean"

# ---- distinctness --------------------------------------------------------
$a = Get-ParPaths "ut_a"; $b = Get-ParPaths "ut_b"
T "two tags give two pipes" ($a.pipe -ne $b.pipe) "$($a.pipe) vs $($b.pipe)"
T "two tags give two configs" ($a.cfg -ne $b.cfg) "$($a.cfg) vs $($b.cfg)"
T "two tags give two journals" ($a.journal -ne $b.journal) "$($a.journal) vs $($b.journal)"
T "two tags give two evidence dirs" ($a.art -ne $b.art) "$($a.art) vs $($b.art)"

# ---- the config writer refuses a shared writable path --------------------
# A new base config could carry a second disk (ata1-master) that the rewriter
# does not know about.  That must be a hard error, not a silent collision.
$p4 = Get-ParPaths "ut_bad"
$badBase = Join-Path $script:ParDir "bc_ut_badbase.txt"
@(
  "romimage: file=`"$($p4.ovmf)`", address=0xffc00000",
  "ata1-master: type=disk, mode=flat, path=`"$($script:ParBoch)\shared_other.img`", cylinders=10, heads=16, spt=63",
  "log: `"$($p4.log)`""
) | Set-Content $badBase -Encoding ASCII
$threw = $false
try { Write-ParConfig -BaseConfig $badBase -OutConfig $p4.cfg -Paths $p4 -Com1Mode "file" | Out-Null } catch { $threw = $true }
T "shared-path config is refused" $threw "ata1-master path=...\bochstest\shared_other.img"
Remove-Item $badBase -Force -ErrorAction SilentlyContinue

foreach ($f in @($p.cfg, $p2.cfg, $p3.cfg, $p4.cfg)) { Remove-Item $f -Force -ErrorAction SilentlyContinue }
if ($script:bad -gt 0) { Write-Host "FAILED: $($script:bad)"; exit 1 }
Write-Host "PASS: all config-derivation checks"
exit 0
