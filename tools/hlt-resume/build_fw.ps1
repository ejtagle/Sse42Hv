# build_fw.ps1 -- build the section-18 proof firmware and its counterfactual.
#
# The proof runs the 2-CPU OVMF/CiLauncher rig with:
#   * the driver sources of this tree (`hw/svm` at HEAD, which contains the
#     resumable-HLT change), and
#   * the launcher's test-only CI_LAUNCHER_HLT_IDLE block enabled.
#
# The counterfactual (`-Variant prefix`) is the same launcher payload against
# the PRE-FIX driver: `master`'s `hw/svm` sources, i.e. the parent commit of
# this branch, where a guest HLT ended the launch.  It must stop at the first
# HLT; the fixed image must idle and wake six times.
#
# The staged EDK II package is <EdkRoot>\Sse42Hv; this script rewrites the
# staged files only.  The committed default of CI_LAUNCHER_HLT_IDLE stays 0 and
# `hw/svm/SvmBuildFlags.h` stays at SSE42HV_SVM_SELFTEST 0: the rig build flips
# the staged copy of the launcher, exactly like build-profiles.ps1 -SvmSelftest
# flips the staged SvmBuildFlags.h.  The AMD-V backend itself is unconditional.
#
#   powershell -ExecutionPolicy Bypass -File tools\hlt-resume\build_fw.ps1
#   powershell -ExecutionPolicy Bypass -File tools\hlt-resume\build_fw.ps1 -Variant prefix
#
# Output: out/rig/OVMF-ci-launcher-hlt.fd or out/rig/OVMF-ci-launcher-prefix.fd
# plus its SHA256, which run.ps1 then boots.
[CmdletBinding()]
param(
    [ValidateSet('fixed', 'prefix')]
    [string]$Variant = 'fixed',
    [string]$EdkRoot = '',
    [string]$RepoRoot = '',
    [string]$OutDir = ''
)

$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
if ($RepoRoot -ne '') { $repo = (Resolve-Path $RepoRoot).Path }
if ($EdkRoot -eq '') { $EdkRoot = Join-Path $repo '..\..\..\edkenv\edk2' }
$EdkRoot = (Resolve-Path $EdkRoot).Path
if ($OutDir -eq '') { $OutDir = Join-Path $repo 'out\rig' }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$stageDxe = Join-Path $EdkRoot 'Sse42Hv\Sse42HvDxe'
$stageLauncher = Join-Path $EdkRoot 'Sse42Hv\CiLauncher\CiLauncher.c'
if (-not (Test-Path $stageDxe)) { throw "missing staged package: $stageDxe" }
if (-not (Test-Path $stageLauncher)) { throw "missing staged launcher: $stageLauncher" }

# ---------------------------------------------------------------------------
# 1) The driver sources for this arm.
# ---------------------------------------------------------------------------
$svmFiles = @(Get-ChildItem (Join-Path $repo 'hw\svm') -File)
if ($Variant -eq 'fixed') {
    #
    # HEAD == the branch tip == the fixed dispatcher.  Assert it really carries
    # the change so a wrong tree cannot silently build a "fixed" image that is
    # not one.
    #
    if ((Select-String -Path (Join-Path $repo 'hw\svm\Svm.c') -Pattern 'HltResumable').Count -eq 0) {
        throw 'hw/svm/Svm.c has no HltResumable: this is not the fixed tree'
    }
    foreach ($f in $svmFiles) {
        Copy-Item $f.FullName (Join-Path $stageDxe $f.Name) -Force
    }
    Write-Output ("fixed driver staged: {0} hw/svm file(s) from {1}" -f $svmFiles.Count, $repo)
} else {
    #
    # PRE-FIX: the parent commit's three changed sources, byte-exact from git
    # (cmd redirection, so no PowerShell newline rewriting).  The other hw/svm
    # files are identical on both sides, but stage them too so the package is
    # not a mix of two trees.
    #
    foreach ($f in $svmFiles) {
        if ($f.Name -in @('Svm.c', 'Svm.h', 'SvmHost.c')) {
            cmd /c "git -C `"$repo`" show master:hw/svm/$($f.Name) > `"$(Join-Path $stageDxe $f.Name)`""
            if ($LASTEXITCODE -ne 0) { throw "git show failed for $($f.Name)" }
        } else {
            Copy-Item $f.FullName (Join-Path $stageDxe $f.Name) -Force
        }
    }
    if ((Select-String -Path (Join-Path $stageDxe 'Svm.c') -Pattern 'HltResumable').Count -ne 0) {
        throw 'the prefix arm staged a driver that already has HltResumable'
    }
    Write-Output 'prefix driver staged: master (pre-fix) Svm.c/Svm.h/SvmHost.c + this tree''s other hw/svm files'
}

# ---------------------------------------------------------------------------
# 2) The launcher payload, knob flipped in the staged copy only, and the
#    driver's evidence switch.  The committed sources keep both at 0 (the
#    shipped profile); only the staged copies of the rig build are 1.
# ---------------------------------------------------------------------------
$flagsPath = Join-Path $stageDxe 'SvmBuildFlags.h'
$flags = [IO.File]::ReadAllText($flagsPath)
#
# ONE IMAGE, BOTH BACK-ENDS: the AMD-V backend is compiled in unconditionally
# (the old SSE42HV_SVM_LAUNCH flag is removed).  This evidence build only turns
# on the M1..M3c cascade, exactly like build-profiles.ps1 -SvmSelftest.
#
$flags = $flags.Replace('#define SSE42HV_SVM_SELFTEST 0', '#define SSE42HV_SVM_SELFTEST 1')
[IO.File]::WriteAllText($flagsPath, $flags)
if ((Select-String -Path $flagsPath -Pattern 'SSE42HV_SVM_LAUNCH').Count -ne 0) {
    throw 'staged SvmBuildFlags.h re-introduced SSE42HV_SVM_LAUNCH; the AMD-V backend is unconditional'
}
if ((Select-String -Path $flagsPath -Pattern '^#define SSE42HV_SVM_BACKEND').Count -ne 0) {
    throw 'staged SvmBuildFlags.h re-introduced SSE42HV_SVM_BACKEND; it gated nothing and was deleted'
}
if ((Select-String -Path $flagsPath -Pattern '^#define SSE42HV_SVM_SELFTEST 1').Count -ne 1) {
    throw 'staged SvmBuildFlags.h does not read SSE42HV_SVM_SELFTEST 1'
}

Copy-Item (Join-Path $repo 'hw\ci\launcher\CiLauncher.c') $stageLauncher -Force
$text = [IO.File]::ReadAllText($stageLauncher)
$flipped = $text.Replace('#define CI_LAUNCHER_HLT_IDLE  0', '#define CI_LAUNCHER_HLT_IDLE  1')
if ($flipped -eq $text) { throw 'could not flip CI_LAUNCHER_HLT_IDLE in the staged launcher' }
[IO.File]::WriteAllText($stageLauncher, $flipped, (New-Object System.Text.UTF8Encoding($false)))
if ((Select-String -Path $stageLauncher -Pattern '^#define CI_LAUNCHER_HLT_IDLE  1').Count -ne 1) {
    throw 'staged launcher does not read CI_LAUNCHER_HLT_IDLE 1'
}

# ---------------------------------------------------------------------------
# 3) Build OVMF.  Incremental: only the staged driver and the launcher change.
# ---------------------------------------------------------------------------
$env:WORKSPACE       = $EdkRoot
$env:EDK_TOOLS_PATH  = Join-Path $EdkRoot 'BaseTools'
$env:BASE_TOOLS_PATH = $env:EDK_TOOLS_PATH
$env:CONF_PATH       = Join-Path $EdkRoot 'Conf'
$env:PYTHON_COMMAND  = 'python'
$env:PYTHONPATH      = Join-Path $EdkRoot 'BaseTools\Source\Python'
$env:EDK_NO_MP       = '1'
$env:PATH = (Join-Path $repo '..\..\..\tools\nasm-3.02') + ';' +
            (Join-Path $repo '..\..\..\iasl_stage') + ';' +
            (Join-Path $EdkRoot 'BaseTools\Bin\Win32') + ';' +
            'C:\Program Files\LLVM\bin;' +
            (Join-Path $EdkRoot 'BaseTools\BinWrappers\WindowsLike') + ';' + $env:PATH

$log = Join-Path $OutDir ("build_{0}.log" -f $Variant)
Push-Location $EdkRoot
try {
    cmd /c "python -u BaseTools\Source\Python\build\build.py -p OvmfPkg\OvmfPkgX64-ci.dsc -a X64 -t CLANGPDB -b DEBUG -D DEBUG_ON_SERIAL_PORT=FALSE -D NETWORK_TLS_ENABLE=FALSE -D SECURE_BOOT_ENABLE=FALSE -D TPM_ENABLE=FALSE -D SMM_REQUIRE=FALSE -n 4 > `"$log`" 2>&1"
    $rc = $LASTEXITCODE
} finally {
    Pop-Location
}
if ($rc -ne 0) {
    Select-String -Path $log -Pattern ':\s*error\s+[A-Z0-9]{1,5}:|error F0|error 7000|CiLauncher\.c.*error' |
        Select-Object -First 10 | ForEach-Object { $_.Line }
    throw "OVMF build FAILED rc=$rc (log $log)"
}

$fd = Join-Path $EdkRoot 'Build\OvmfX64\DEBUG_CLANGPDB\FV\OVMF.fd'
if (-not (Test-Path $fd)) { throw "missing $fd" }
$name = if ($Variant -eq 'fixed') { 'OVMF-ci-launcher-hlt.fd' } else { 'OVMF-ci-launcher-prefix.fd' }
$dest = Join-Path $OutDir $name
Copy-Item $fd $dest -Force
$hash = (Get-FileHash $dest -Algorithm SHA256).Hash
Write-Output ("{0} FIRMWARE: {1} bytes sha256={2}" -f $Variant.ToUpper(), (Get-Item $dest).Length, $hash)
