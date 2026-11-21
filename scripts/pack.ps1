param(
    [Parameter(Mandatory = $true)]
    [string]$PulseExe,
    [string]$BuildBinDir = "build/bin",
    [string]$OutDir = "dist",
    [switch]$BundleVcRedist
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
$PulseExtPy = Join-Path $RepoRoot "third_party/pulse/tools/extensions/pulse_ext.py"
$TemplateManifest = Join-Path $RepoRoot "manifest.template.json"
$BinDir = Join-Path $RepoRoot $BuildBinDir
$DistDir = Join-Path $RepoRoot $OutDir

$MainDll = Join-Path $BinDir "pulse_cad_preview.dll"
$WorkerExe = Join-Path $BinDir "cad_worker.exe"

if (-not (Test-Path $MainDll)) { throw "Missing $MainDll. Build the project first." }
if (-not (Test-Path $WorkerExe)) { throw "Missing $WorkerExe. Build the project first." }

if (Test-Path $DistDir) {
    Remove-Item -Recurse -Force $DistDir
}
New-Item -ItemType Directory -Path $DistDir | Out-Null

# 1. Stage main DLL and isolated worker EXE
Copy-Item $MainDll $DistDir
Copy-Item $WorkerExe $DistDir
$SidecarFiles = @("cad_worker.exe")

# 2. Stage any extra DLLs present in build/bin
Get-ChildItem -Path $BinDir -Filter "*.dll" | Where-Object { $_.Name -ne "pulse_cad_preview.dll" } | ForEach-Object {
    Copy-Item $_.FullName $DistDir
    $SidecarFiles += $_.Name
}

# 3. Optionally bundle MSVC x64 CRT redistributable DLLs so target PCs don't need latest VC++ Redist installed
if ($BundleVcRedist) {
    $VsWhere = "C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe"
    $VsPath = & $VsWhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    $RedistRoot = Join-Path $VsPath "VC\Redist\MSVC"
    $CrtDir = Get-ChildItem -Path $RedistRoot -Directory -ErrorAction SilentlyContinue |
        Sort-Object Name -Descending |
        ForEach-Object { Get-ChildItem -Path (Join-Path $_.FullName "x64") -Filter "Microsoft.VC*.CRT" -Directory -ErrorAction SilentlyContinue } |
        Select-Object -First 1
    if (-not $CrtDir) {
        throw "Could not locate MSVC x64 CRT redist directory under $RedistRoot."
    }
    foreach ($crtDll in @("msvcp140.dll", "vcruntime140.dll", "vcruntime140_1.dll")) {
        $src = Join-Path $CrtDir.FullName $crtDll
        if (Test-Path $src) {
            Copy-Item $src (Join-Path $DistDir $crtDll)
            if ($SidecarFiles -notcontains $crtDll) {
                $SidecarFiles += $crtDll
            }
        }
    }
    Write-Host "Bundled MSVC x64 CRT DLLs from $($CrtDir.FullName)"
}

# 4. Include OpenCASCADE LGPL 2.1 + Exception license notices (required for redistribution)
$OcctLicenses = @(
    @{ Src = (Join-Path $RepoRoot "third_party/occt-src/LICENSE_LGPL_21.txt"); Name = "LICENSE_OCCT_LGPL_21.txt" },
    @{ Src = (Join-Path $RepoRoot "third_party/occt-src/OCCT_LGPL_EXCEPTION.txt"); Name = "OCCT_LGPL_EXCEPTION.txt" }
)
foreach ($lic in $OcctLicenses) {
    if (Test-Path $lic.Src) {
        Copy-Item $lic.Src (Join-Path $DistDir $lic.Name)
        $SidecarFiles += $lic.Name
    }
}

if ($SidecarFiles.Count -gt 63) {
    throw "Pulse native packages allow at most 63 sidecar files; found $($SidecarFiles.Count)."
}

$ManifestOut = Join-Path $DistDir "manifest.json"
$PackOut = Join-Path $DistDir "pulse-cad-preview.pulse-ext"

$ManifestArgs = @(
    $PulseExtPy,
    "--pulse", $PulseExe,
    "--json", "native-manifest", $TemplateManifest,
    "--library", (Join-Path $DistDir "pulse_cad_preview.dll")
)
foreach ($f in $SidecarFiles) {
    $ManifestArgs += @("--file", (Join-Path $DistDir $f))
}
$ManifestArgs += @("--output", $ManifestOut)

Write-Host "Generating native manifest with $($SidecarFiles.Count) sidecar file(s)..."
& python @ManifestArgs
if ($LASTEXITCODE -ne 0) { throw "native-manifest failed." }

Write-Host "Packing .pulse-ext archive..."
& python $PulseExtPy --pulse $PulseExe --json pack $ManifestOut --output $PackOut
if ($LASTEXITCODE -ne 0) { throw "pack failed." }

Write-Host "Verifying .pulse-ext archive..."
& python $PulseExtPy --pulse $PulseExe --json verify $PackOut
if ($LASTEXITCODE -ne 0) { throw "verify failed." }

Write-Host ""
Write-Host "Package ready: $PackOut"
