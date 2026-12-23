#Requires -Version 5.1
param(
    [switch]$DebugBuild
)

$ErrorActionPreference = "Stop"
$ProjectRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$BuildDir = Join-Path $ProjectRoot "build"
New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) {
    throw "vswhere.exe not found. Please install Visual Studio 2022 with C++ Desktop Development workload."
}
$vsInstall = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsInstall) {
    $vsInstall = & $vswhere -latest -products * -property installationPath
}
$vcvars = Join-Path $vsInstall "VC\Auxiliary\Build\vcvars64.bat"
if (-not (Test-Path $vcvars)) {
    throw "vcvars64.bat not found at $vcvars"
}

$sources = @(
    "src\main.cpp",
    "src\config.cpp",
    "src\cursor_guard.cpp",
    "src\motion_engine.cpp",
    "src\sdf_rasterizer.cpp",
    "src\gpu_tiles.cpp",
    "src\d3d_renderer.cpp",
    "src\settings_ui.cpp",
    "src\tray_ui.cpp",
    "src\uiaccess_installer.cpp"
)

$outExe = Join-Path $BuildDir "FluidCursor.exe"
# Keep global /fp:precise so config.cpp std::isfinite & VBlank timing retain strict IEEE-754 guarantees.
$optFlags = if ($DebugBuild) { "/Od /Zi /D_DEBUG /MDd" } else { "/O2 /GL /Gw /GF /DNDEBUG /MT" }
$delayLoadDlls = @(
    "gdiplus.dll",
    "comctl32.dll",
    "comdlg32.dll",
    "winhttp.dll",
    "magnification.dll",
    "dwmapi.dll",
    "winmm.dll",
    "api-ms-win-shcore-scaling-l1-1-1.dll",
    "shell32.dll",
    "ole32.dll"
)
$delayLoadFlags = ($delayLoadDlls | ForEach-Object { "/DELAYLOAD:$_" }) -join " "
$linkFlags = if ($DebugBuild) {
    "/DEBUG /SUBSYSTEM:WINDOWS $delayLoadFlags"
} else {
    "/LTCG /OPT:REF /OPT:ICF /SUBSYSTEM:WINDOWS $delayLoadFlags"
}

$libs = @(
    "user32.lib",
    "gdi32.lib",
    "shell32.lib",
    "ole32.lib",
    "advapi32.lib",
    "dwmapi.lib",
    "winmm.lib",
    "windowscodecs.lib",
    "shcore.lib",
    "comctl32.lib",
    "comdlg32.lib",
    "magnification.lib",
    "winhttp.lib",
    "gdiplus.lib",
    "delayimp.lib"
) -join " "

$clCmd = "cl.exe /nologo /std:c++20 /EHsc /W4 /WX- /utf-8 /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN $optFlags /Fo`"build\\`" /Fe`"build\FluidCursor.exe`" $($sources -join ' ') /link $linkFlags $libs"

$batFile = Join-Path $BuildDir "run_build.bat"
@"
@echo off
call "$vcvars" >nul 2>&1
if errorlevel 1 exit /b 1
cl.exe /nologo /std:c++20 /EHsc /utf-8 /MT /Fobuild\compile_tiles.obj /Febuild\compile_tiles.exe tools\compile_tiles.cpp d3dcompiler.lib
if errorlevel 1 exit /b 1
build\compile_tiles.exe > build\gpu_tiles_cs.h
if errorlevel 1 exit /b 1
$clCmd
"@ | Set-Content -Path $batFile -Encoding ASCII

Write-Host "Building FluidCursor (C++20 / CPU + optional GPU tiles)..." -ForegroundColor Cyan
Push-Location $ProjectRoot
try {
    & cmd.exe /c "build\run_build.bat"
    if ($LASTEXITCODE -ne 0) {
        throw "Build failed with exit code $LASTEXITCODE"
    }
} finally {
    Pop-Location
}

$srcCfg = Join-Path $ProjectRoot "config.json"
$dstCfg = Join-Path $BuildDir "config.json"
if ((Test-Path $srcCfg) -and (-not (Test-Path $dstCfg))) {
    Copy-Item $srcCfg $dstCfg
}

Write-Host "Build succeeded: $outExe" -ForegroundColor Green
Get-Item $outExe | Select-Object Name, Length, LastWriteTime
