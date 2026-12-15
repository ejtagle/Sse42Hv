# WinPE tool injection with dependencies
# This script injects powercfg, pnputil, and their dependencies into a mounted WIM.
# Usage: .\winpe-tools-injection.ps1 -MountDir <path> -HostSys32 <path>

param(
    [Parameter(Mandatory=$true)]
    [string]$MountDir,
    
    [Parameter(Mandatory=$true)]
    [string]$HostSys32
)

$ErrorActionPreference = 'Stop'

# Helper to take ownership, strip attributes, and copy
function Inject-SystemFile {
    param([string]$RelativePath)
    
    $src = Join-Path $HostSys32 $RelativePath
    $dst = Join-Path $MountDir $RelativePath
    
    if (-not (Test-Path $src)) {
        Write-Output "warning: $RelativePath not found on host, skipping"
        return $false
    }
    
    # Ensure destination directory exists
    $dstDir = Split-Path $dst -Parent
    if (-not (Test-Path $dstDir)) {
        New-Item -ItemType Directory -Path $dstDir -Force | Out-Null
    }
    
    # If destination exists, take ownership and strip attributes
    if (Test-Path $dst) {
        Write-Output "  taking ownership of existing $RelativePath..."
        & takeown /f $dst /a /d y 2>&1 | Out-Null
        & icacls $dst /grant "*S-1-5-32-544:F" /q 2>&1 | Out-Null
        & attrib -R -S -H $dst 2>&1 | Out-Null
    }
    
    # Copy the file
    Copy-Item $src $dst -Force
    Write-Output "injected $RelativePath"
    return $true
}

$guestSys32 = Join-Path $MountDir 'Windows\System32'

# 1. Core executables (skip wmic.exe - removed in Server 2025)
$exes = @(
    'powercfg.exe',
    'pnputil.exe'
)

# 2. Required DLL dependencies for powercfg and pnputil
$dlls = @(
    'powrprof.dll',    # Core power management API
    'umpo.dll',        # User-mode Power Service client
    'umpdc.dll',       # User-mode Power Dependency Coordinator
    'energy.dll',      # Power efficiency diagnostics
    'pnputil.dll',     # PnPUtil backend library
    'drvstore.dll',    # Driver Store API
    'newdev.dll',      # Device installation library
    'difxapi.dll'      # Driver Install Frameworks API
)

# 3. MUI language resources (required for console output)
$muis = @(
    'en-US\powercfg.exe.mui',
    'en-US\pnputil.exe.mui',
    'en-US\powrprof.dll.mui',
    'en-US\drvstore.dll.mui'
)

Write-Output "=== Injecting WinPE tools ==="
Write-Output "Host System32: $HostSys32"
Write-Output "Mount dir: $MountDir"
Write-Output ""

$injected = @()
$failed = @()

# Inject executables
Write-Output "--- Executables ---"
foreach ($exe in $exes) {
    if (Inject-SystemFile -RelativePath $exe) {
        $injected += $exe
    } else {
        $failed += $exe
    }
}

# Inject DLLs
Write-Output "`n--- DLL dependencies ---"
foreach ($dll in $dlls) {
    if (Inject-SystemFile -RelativePath $dll) {
        $injected += $dll
    } else {
        $failed += $dll
    }
}

# Inject MUI files
Write-Output "`n--- MUI language resources ---"
foreach ($mui in $muis) {
    if (Inject-SystemFile -RelativePath $mui) {
        $injected += $mui
    } else {
        $failed += $mui
    }
}

Write-Output "`n=== Summary ==="
Write-Output "Injected: $($injected.Count) files"
Write-Output "Failed: $($failed.Count) files"

if ($failed.Count -gt 0) {
    Write-Output "Failed files:"
    $failed | ForEach-Object { Write-Output "  - $_" }
}

return $injected.Count