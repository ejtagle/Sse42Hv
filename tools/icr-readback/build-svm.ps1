# build-svm.ps1 -- build a scratch SVM-enabled Bochs from the patched tree.
#
#   .\build-svm.ps1 -Source <patched bochs source root> -Scratch E:\icr-readback\bochs-svm
#
# Copies the tree to scratch, flips BX_SUPPORT_SVM to 1 in config.h, builds
# Release|x64 with the VS2019 v142 toolset and leaves bochs-svm.exe next to the
# scratch tree.  Nothing in the shared tree is modified and no Bochs source file
# is patched.
[CmdletBinding()]
param(
    [string]$Source = 'C:\Users\ejtagle\Documents\deepseek-harness\default-workspace\edkenv\Bochs\bochs',
    [string]$Scratch = 'E:\icr-readback\bochs-svm',
    [string]$MsBuild = 'C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools\MSBuild\Current\Bin\MSBuild.exe'
)
$ErrorActionPreference = 'Stop'
if (-not (Test-Path (Join-Path $Source 'config.h'))) { throw "not a Bochs source root: $Source" }
if (-not (Test-Path $MsBuild)) { throw "MSBuild not found: $MsBuild" }

Write-Host "=== copy $Source -> $Scratch"
robocopy $Source $Scratch /MIR /NFL /NDL /NJH /NJS /R:1 /W:1 | Out-Null
Get-ChildItem $Scratch -Recurse -Include *.lock -ErrorAction SilentlyContinue | Remove-Item -Force

$cfg = Join-Path $Scratch 'config.h'
$t = [IO.File]::ReadAllText($cfg)
if ($t -notmatch '#define BX_SUPPORT_SVM 1') {
    $t = $t -replace '#define BX_SUPPORT_SVM 0', '#define BX_SUPPORT_SVM 1'
    [IO.File]::WriteAllText($cfg, $t, (New-Object System.Text.UTF8Encoding($false)))
}
Select-String -Path $cfg -Pattern 'BX_SUPPORT_SVM ' | Select-Object -First 1 | ForEach-Object { Write-Host $_.Line }

$log = Join-Path $Scratch 'build-svm.log'
$sw = [Diagnostics.Stopwatch]::StartNew()
& $MsBuild (Join-Path $Scratch 'vs2019\bochs.vcxproj') /p:Configuration=Release /p:Platform=x64 `
    /p:PlatformToolset=v142 /m /nr:false /v:minimal /nologo *> $log
$rc = $LASTEXITCODE
$sw.Stop()
Write-Host ("msbuild rc={0} wall={1:N0}s log={2}" -f $rc, $sw.Elapsed.TotalSeconds, $log)
$exe = Join-Path $Scratch 'obj-release\bochs.exe'
if (-not (Test-Path $exe)) { Get-Content $log -Tail 40; throw "no bochs.exe" }
Copy-Item $exe (Join-Path $Scratch 'bochs-svm.exe') -Force
$out = Get-Item (Join-Path $Scratch 'bochs-svm.exe')
Write-Host ("bochs-svm.exe {0} bytes sha256={1}" -f $out.Length, (Get-FileHash $out.FullName -Algorithm SHA256).Hash)
