param(
    [Parameter(Mandatory = $true)]
    [string]$PulseExe,
    [string]$Version = "0.1.0",
    [switch]$BundleVcRedist
)

$ErrorActionPreference = "Stop"

$RepoRoot = Split-Path -Parent $PSScriptRoot
$DistDir = Join-Path $RepoRoot "dist"
$ReleaseDir = Join-Path $RepoRoot "release"
$KeyDir = Join-Path $RepoRoot "local-signing-key"
$PackScript = Join-Path $RepoRoot "scripts/pack.ps1"
$SignScript = Join-Path $RepoRoot "scripts/sign_package.py"

# 1. Pack .pulse-ext (with OCCT licenses and optional VC++ CRT)
$PackParams = @{ PulseExe = $PulseExe }
if ($BundleVcRedist) { $PackParams["BundleVcRedist"] = $true }
& $PackScript @PackParams

# 2. Sign dist/manifest.json -> dist/pulse-cad-preview.sig.json
& python $SignScript --pulse $PulseExe
if ($LASTEXITCODE -ne 0) { throw "Signing failed." }

# 3. Assemble clean GitHub Release upload directory (NEVER copies private.blob!)
if (Test-Path $ReleaseDir) {
    Remove-Item -Recurse -Force $ReleaseDir
}
New-Item -ItemType Directory -Path $ReleaseDir | Out-Null

$PkgAsset = Join-Path $ReleaseDir "pulse-cad-preview-v$Version.pulse-ext"
$SigAsset = Join-Path $ReleaseDir "pulse-cad-preview-v$Version.sig.json"
$PubAsset = Join-Path $ReleaseDir "publisher.public.blob"

Copy-Item (Join-Path $DistDir "pulse-cad-preview.pulse-ext") $PkgAsset
Copy-Item (Join-Path $DistDir "pulse-cad-preview.sig.json") $SigAsset
Copy-Item (Join-Path $KeyDir "public.blob") $PubAsset

$PkgHash = (Get-FileHash -Algorithm SHA256 $PkgAsset).Hash.ToLower()
$SigHash = (Get-FileHash -Algorithm SHA256 $SigAsset).Hash.ToLower()
$PubHash = (Get-FileHash -Algorithm SHA256 $PubAsset).Hash.ToLower()

$NotesPath = Join-Path $ReleaseDir "RELEASE_NOTES.md"
@"
# Pulse CAD 3D Preview v$Version

- **Supported Formats**: ``.step``, ``.stp``, ``.stl``, ``.iges``, ``.igs``, ``.brep``, ``.brp``
- **Features**:
  - Spacebar quick preview (offscreen D3D11 4x MSAA, crash-isolated worker process)
  - Interactive 3D Viewer (``Ctrl + Alt + 3`` or context menu): Orbit, Pan, Zoom, Standard Views, Wireframe/Edges, Real-time Exploded View
- **Target**: Windows x64 / Pulse Native SDK Preview 3
- **CAD Engine**: OpenCASCADE Technology 7.9.1 (LGPL 2.1 with OCCT Exception; notices bundled)

## Verification Info

- **Publisher Fingerprint (SHA-256 of ``publisher.public.blob``)**:
  ``$PubHash``
- **Package SHA-256** (``pulse-cad-preview-v$Version.pulse-ext``):
  ``$PkgHash``
- **Signature SHA-256** (``pulse-cad-preview-v$Version.sig.json``):
  ``$SigHash``

## Installation on Another PC (PowerShell)

Download the 3 release assets into one folder, and run with Pulse's official ``tools/extensions`` scripts (from ``jimmgreen/pulse``):

``````powershell
`$PulseExe = "C:\Program Files\Pulse\pulse.exe"
`$ToolsDir = "C:\Path\To\pulse\tools\extensions"

# 1. Trust this publisher (one-time)
python "`$ToolsDir\package_signing.py" trust ``
  --store "`$env:LOCALAPPDATA\Pulse\extensions" ``
  --public-key ".\publisher.public.blob" ``
  --fingerprint $PubHash

# 2. Verify & install (requires explicit --allow-native consent)
python "`$ToolsDir\pulse_ext.py" --pulse `$PulseExe verify ".\pulse-cad-preview-v$Version.pulse-ext" ``
  --signature ".\pulse-cad-preview-v$Version.sig.json" ``
  --policy "`$env:LOCALAPPDATA\Pulse\extensions\signature-policy.json"

python "`$ToolsDir\pulse_ext.py" --pulse `$PulseExe install ".\pulse-cad-preview-v$Version.pulse-ext" ``
  --signature ".\pulse-cad-preview-v$Version.sig.json" --allow-native

python "`$ToolsDir\pulse_ext.py" --pulse `$PulseExe enable community.cad-preview --allow-native
``````

Restart Pulse completely to activate.
"@ | Set-Content -Encoding UTF8 -Path $NotesPath

Write-Host ""
Write-Host "============================================================"
Write-Host "GitHub Release bundle ready in: $ReleaseDir"
Write-Host "Files safe to upload to GitHub Releases:"
Get-ChildItem $ReleaseDir | ForEach-Object {
    Write-Host ("  - {0} ({1:N2} MB)" -f $_.Name, ($_.Length / 1MB))
}
Write-Host "Publisher Fingerprint: $PubHash"
Write-Host "REMINDER: NEVER upload local-signing-key/private.blob!"
Write-Host "============================================================"
