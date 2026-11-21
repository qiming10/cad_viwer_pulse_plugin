param(
    [string]$VersionTag = "V7_9_1",
    [string]$SourceDir = "third_party/occt-src",
    [string]$BuildDir = "third_party/occt-build",
    [string]$InstallDir = "third_party/occt-install"
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
$SrcPath = (Join-Path $RepoRoot $SourceDir) -replace '\\', '/'
$BldPath = (Join-Path $RepoRoot $BuildDir) -replace '\\', '/'
$InstPath = (Join-Path $RepoRoot $InstallDir) -replace '\\', '/'

if (-not (Test-Path (Join-Path $RepoRoot "$SourceDir/CMakeLists.txt"))) {
    throw "OpenCASCADE source not found at $SrcPath. Clone tag $VersionTag first."
}

$VsWhere = "C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe"
$VsPath = & $VsWhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $VsPath) {
    throw "Visual Studio x64 C++ toolchain not found."
}
$VcVars = Join-Path $VsPath "VC\Auxiliary\Build\vcvars64.bat"

# Clean stale build cache if previous configure failed
if (Test-Path (Join-Path $RepoRoot "$BuildDir/CMakeCache.txt")) {
    Remove-Item -Force (Join-Path $RepoRoot "$BuildDir/CMakeCache.txt")
}

$CmakeInitFile = Join-Path $RepoRoot "third_party/occt-cmake-init.cmake"
@"
set(CMAKE_BUILD_TYPE "Release" CACHE STRING "" FORCE)
set(CMAKE_TRY_COMPILE_CONFIGURATION "Release" CACHE STRING "" FORCE)
set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "Embedded" CACHE STRING "" FORCE)
set(CMAKE_EXPORT_NO_PACKAGE_REGISTRY ON CACHE BOOL "" FORCE)
set(INSTALL_DIR "$InstPath" CACHE PATH "" FORCE)
set(BUILD_LIBRARY_TYPE "Static" CACHE STRING "" FORCE)
set(BUILD_CPP_STANDARD "C++20" CACHE STRING "" FORCE)
set(BUILD_MODULE_FoundationClasses OFF CACHE BOOL "" FORCE)
set(BUILD_MODULE_ModelingData OFF CACHE BOOL "" FORCE)
set(BUILD_MODULE_ModelingAlgorithms OFF CACHE BOOL "" FORCE)
set(BUILD_MODULE_Visualization OFF CACHE BOOL "" FORCE)
set(BUILD_MODULE_ApplicationFramework OFF CACHE BOOL "" FORCE)
set(BUILD_MODULE_DataExchange OFF CACHE BOOL "" FORCE)
set(BUILD_MODULE_DETools OFF CACHE BOOL "" FORCE)
set(BUILD_MODULE_Draw OFF CACHE BOOL "" FORCE)
set(BUILD_ADDITIONAL_TOOLKITS "TKDESTEP;TKDEIGES;TKXCAF;TKMesh;TKPrim" CACHE STRING "" FORCE)
set(USE_FREETYPE OFF CACHE BOOL "" FORCE)
set(USE_TK OFF CACHE BOOL "" FORCE)
set(USE_OPENGL OFF CACHE BOOL "" FORCE)
set(USE_FREEIMAGE OFF CACHE BOOL "" FORCE)
set(USE_FFMPEG OFF CACHE BOOL "" FORCE)
set(USE_OPENVR OFF CACHE BOOL "" FORCE)
set(USE_RAPIDJSON OFF CACHE BOOL "" FORCE)
set(USE_DRACO OFF CACHE BOOL "" FORCE)
set(USE_TBB OFF CACHE BOOL "" FORCE)
set(USE_EIGEN OFF CACHE BOOL "" FORCE)
set(BUILD_DOC_Overview OFF CACHE BOOL "" FORCE)
set(BUILD_SAMPLES_QT OFF CACHE BOOL "" FORCE)
set(BUILD_SAMPLES_MFC OFF CACHE BOOL "" FORCE)
set(BUILD_Inspector OFF CACHE BOOL "" FORCE)
"@ | Set-Content -Encoding UTF8 -Path $CmakeInitFile

$InitPath = $CmakeInitFile -replace '\\', '/'
$Cmd = "`"$VcVars`" && cmake -S `"$SrcPath`" -B `"$BldPath`" -G Ninja -C `"$InitPath`" -DCMAKE_POLICY_DEFAULT_CMP0141=NEW && cmake --build `"$BldPath`" && cmake --install `"$BldPath`""

cmd /c $Cmd
if ($LASTEXITCODE -ne 0) {
    throw "OpenCASCADE $VersionTag build/install failed with exit code $LASTEXITCODE"
}
Write-Host "OpenCASCADE $VersionTag successfully installed to $InstPath"
