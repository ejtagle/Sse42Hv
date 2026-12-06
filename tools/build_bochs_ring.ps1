# Build the Sse42Hv debug-log-ring Bochs (the BX_LOG_RING host hook).
#
#   powershell -ExecutionPolicy Bypass -File tools\build_bochs_ring.ps1 [-WhatIf]
#
# The hook lives in edkenv\Bochs\bochs\iodev\keyboard.cc next to the proven
# BX_VGA_RGB/BX_GEOM remote-control code: same 20 ms emulated timer, same
# environment-variable gating, no bochsrc change.  It is built the same way
# the VGA hook was - the MSVC VS2019 solution, Release|x64 - because the
# existing obj-release tree is an MSVC build.
#
# This script deliberately does NOT change the binary every other agent's rig
# uses.  It:
#   1. saves obj-release\bochs.exe as obj-release\bochs-preLogRing.exe (once),
#   2. incrementally rebuilds the solution (only keyboard.cc relinks),
#   3. copies the result to obj-release\bochs-logring.exe,
#   4. restores obj-release\bochs.exe byte-for-byte.
# Rigs that want the ring pass -Bochs <path>\bochs-logring.exe to run_par.ps1.
param(
    [switch]$WhatIf,
    [switch]$Force
)

$ErrorActionPreference = "Stop"
$root = "C:\Users\ejtagle\Documents\deepseek-harness\default-workspace"
$bx   = Join-Path $root "edkenv\Bochs\bochs"
$obj  = Join-Path $bx "obj-release"
$sln  = Join-Path $bx "vs2019\bochs.sln"
$msb  = "C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools\MSBuild\Current\Bin\MSBuild.exe"
$exe  = Join-Path $obj "bochs.exe"
$bak  = Join-Path $obj "bochs-preLogRing.exe"
$dst  = Join-Path $obj "bochs-logring.exe"

if (-not (Test-Path $msb)) { throw "MSBuild not found: $msb" }
if (-not (Test-Path $sln)) { throw "solution not found: $sln" }
if (-not (Test-Path $exe)) { throw "existing bochs.exe not found: $exe" }

function Hash([string]$p) { if (Test-Path $p) { (Get-FileHash $p -Algorithm SHA256).Hash } else { "" } }

$before = Hash $exe
Write-Output "existing bochs.exe: $((Get-Item $exe).Length) B sha256=$before"

if ($WhatIf) {
    Write-Output "WhatIf: would back up to $bak, build $sln Release|x64, copy to $dst, restore bochs.exe"
    exit 0
}

# The MSVC link is not bit-reproducible (embedded timestamps), so a rebuild
# changes the hash.  Keep the already-built ring binary unless -Force is given:
# the rig evidence names one binary hash, and re-running this script must not
# silently replace it.
if ((Test-Path $dst) -and -not $Force) {
    Write-Output "ring binary already built: $dst  $((Get-Item $dst).Length) B sha256=$(Hash $dst)"
    Write-Output "pass -Force to rebuild; the shared bochs.exe is left untouched"
    exit 0
}

# 1) Keep a copy of the shared binary.  Never overwrite an existing backup:
#    if a previous run left it, that is the pristine one.
if (-not (Test-Path $bak)) {
    Copy-Item $exe $bak -Force
    Write-Output "backed up shared bochs.exe -> $bak"
} else {
    Write-Output "backup already present: $bak (sha256=$(Hash $bak))"
}

# 2) Incremental build.  Only keyboard.cc changed, so this is one compile and
#    one link; a clean rebuild would cost ~10 minutes and a lot of disk.
$log = Join-Path $bx "vs2019\build_logring.log"
Write-Output "=== msbuild $sln (Release|x64) ==="
$buildStart = Get-Date
$sw = [Diagnostics.Stopwatch]::StartNew()
& $msb $sln /p:Configuration=Release /p:Platform=x64 /m /nr:false /v:minimal /nologo > $log 2>&1
$rc = $LASTEXITCODE
$sw.Stop()
Write-Output ("msbuild rc={0} wall={1:N1}s log={2}" -f $rc, $sw.Elapsed.TotalSeconds, $log)
# bxhub is an unrelated helper that has never linked in this tree (documented
# in docs/DEBUGGER_BUILD_AND_RIP_SAMPLING.md); the rig only needs bochs.exe.
# The build is incremental, so a second run has nothing to do and bochs.exe is
# already the pristine restored copy while bochs-logring.exe holds the hook.
$builtNow = (Hash $exe) -ne (Hash $bak)
if (-not $builtNow -and -not (Test-Path $dst)) {
    if ($rc -ne 0) { Get-Content $log -Tail 40 }
    throw "msbuild did not rebuild bochs.exe (rc=$rc) and no ring binary exists"
}
if ($builtNow -and $rc -ne 0) {
    Write-Output "note: msbuild rc=$rc (bxhub link failure is expected); bochs.exe is the rebuilt one"
}
if (-not $builtNow) {
    Write-Output "nothing rebuilt: using the existing $dst"
}

$built = Hash $exe
Write-Output "built bochs.exe: $((Get-Item $exe).Length) B sha256=$built"

# 3) Private copy for the ring rigs.
if ($builtNow) {
    Copy-Item $exe $dst -Force
}

# Prove the hook is really in the ring binary before advertising it.
$bytes = [IO.File]::ReadAllBytes($dst)
$needle = [Text.Encoding]::ASCII.GetBytes("BX_LOG_RING")
$found = $false
for ($i = 0; $i -le ($bytes.Length - $needle.Length); $i++) {
    if ($bytes[$i] -eq $needle[0] -and $bytes[$i+1] -eq $needle[1] -and $bytes[$i+2] -eq $needle[2]) {
        $ok = $true
        for ($j = 0; $j -lt $needle.Length; $j++) { if ($bytes[$i+$j] -ne $needle[$j]) { $ok = $false; break } }
        if ($ok) { $found = $true; break }
    }
}
if (-not $found) { throw "the ring bochs binary does not contain the BX_LOG_RING string" }
Write-Output "ring bochs    : $dst  $((Get-Item $dst).Length) B sha256=$(Hash $dst)"

# 4) Restore the shared binary so nobody else's rig changes behaviour.
Copy-Item $bak $exe -Force
$after = Hash $exe
Write-Output "restored bochs.exe: sha256=$after"
if ($after -ne (Hash $bak)) { throw "restore failed: shared bochs.exe is not the backup" }

Write-Output ""
Write-Output ("SUMMARY ring-bochs sha256={0} shared-restored={1}" -f (Hash $dst), ($after -eq $before))
exit 0
