param(
    [string]$OcctDir = "",
    [string]$VcpkgToolchain = "",
    [string]$BuildDir = "build",
    [switch]$RunTests
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
$VsWhere = "C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $VsWhere)) {
    throw "vswhere.exe not found. Please install Visual Studio with C++ x64 build tools."
}
$VsPath = & $VsWhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $VsPath) {
    throw "Visual Studio x64 C++ toolchain not found."
}
$VcVars = Join-Path $VsPath "VC\Auxiliary\Build\vcvars64.bat"

$CmakeArgs = @(
    "-S", "`"$RepoRoot`"",
    "-B", "`"$(Join-Path $RepoRoot $BuildDir)`"",
    "-G", "Ninja",
    "-DCMAKE_BUILD_TYPE=Release",
    "-DCMAKE_TRY_COMPILE_CONFIGURATION=Release"
)

if ($VcpkgToolchain) {
    $CmakeArgs += "-DCMAKE_TOOLCHAIN_FILE=`"$VcpkgToolchain`""
    $CmakeArgs += "-DPULSE_CAD_ENABLE_OCCT=ON"
} elseif ($OcctDir) {
    $CmakeArgs += "-DOpenCASCADE_DIR=`"$OcctDir`""
    $CmakeArgs += "-DPULSE_CAD_ENABLE_OCCT=ON"
}

$BuildCmd = "`"$VcVars`" && cmake $($CmakeArgs -join ' ') && cmake --build `"$(Join-Path $RepoRoot $BuildDir)`""
if ($RunTests) {
    $TestExe = Join-Path (Join-Path $RepoRoot $BuildDir) "bin\cad_preview_test.exe"
    $BuildCmd += " && `"$TestExe`""
}

cmd /c $BuildCmd
if ($LASTEXITCODE -ne 0) {
    throw "Build failed with exit code $LASTEXITCODE"
}
