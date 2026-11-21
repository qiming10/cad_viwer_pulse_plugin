"""Generate a local Windows CNG RSA-2048 signing keypair (outside dist/) and sign dist/manifest.json."""
import argparse
import ctypes
import hashlib
import json
from pathlib import Path
import sys

REPO_ROOT = Path(__file__).resolve().parents[1]
PULSE_EXT_TOOLS = REPO_ROOT / "third_party" / "pulse" / "tools" / "extensions"
sys.path.insert(0, str(PULSE_EXT_TOOLS))

import package_signing as signing  # noqa: E402


def generate_cng_rsa_keypair(bits: int = 2048):
    cng = signing.Cng()
    try:
        cng.check(cng.dll.BCryptGenerateKeyPair(cng.algorithm, ctypes.byref(cng.key), bits, 0))
        cng.check(cng.dll.BCryptFinalizeKeyPair(cng.key, 0))
        private_blob = cng.export(private=True)
        public_blob = signing.public_blob(cng.export(private=False))
        return private_blob, public_blob
    finally:
        cng.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--manifest", type=Path, default=REPO_ROOT / "dist" / "manifest.json",
                        help="Path to generated dist/manifest.json")
    parser.add_argument("--key-dir", type=Path, default=REPO_ROOT / "local-signing-key",
                        help="Directory to store/load private.blob and public.blob (kept outside dist/)")
    parser.add_argument("--output", type=Path, default=REPO_ROOT / "dist" / "pulse-cad-preview.sig.json",
                        help="Output detached .sig.json path")
    parser.add_argument("--pulse", type=str, default=r"C:\Path\To\pulse.exe",
                        help="Pulse executable path (for printing follow-up commands)")
    args = parser.parse_args()

    if not args.manifest.is_file():
        print(f"Error: manifest not found at {args.manifest}. Run scripts/pack.ps1 first.", file=sys.stderr)
        return 2

    args.key_dir.mkdir(parents=True, exist_ok=True)
    priv_path = args.key_dir / "private.blob"
    pub_path = args.key_dir / "public.blob"

    if not priv_path.exists() or not pub_path.exists():
        priv_blob, pub_blob = generate_cng_rsa_keypair(2048)
        priv_path.write_bytes(priv_blob)
        pub_path.write_bytes(pub_blob)
        print(f"[NEW] Generated RSA-2048 CNG keypair in: {args.key_dir}")
    else:
        priv_blob = priv_path.read_bytes()
        pub_blob = signing.public_blob(pub_path.read_bytes())
        print(f"[OK] Loaded existing CNG keypair from: {args.key_dir}")

    fingerprint = hashlib.sha256(pub_blob).hexdigest()
    manifest_bytes = args.manifest.read_bytes()
    sig_obj = signing.sign(manifest_bytes, priv_blob)

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(sig_obj, indent=2) + "\n", encoding="utf-8")

    # Self-verify against an in-memory policy containing our public key.
    policy = {
        "formatVersion": 1,
        "requireSigned": True,
        "publishers": [{"id": fingerprint, "publicKey": pub_blob.hex()}],
    }
    verified = signing.verify(manifest_bytes, sig_obj, policy)
    assert verified["signed"] and verified["trusted"] and verified["publisher"] == fingerprint

    pkg_path = args.manifest.parent / "pulse-cad-preview.pulse-ext"
    print(f"[OK] Detached signature written and self-verified: {args.output}")
    print(f"[INFO] Publisher Fingerprint: {fingerprint}")
    print("")
    print("Next steps (PowerShell):")
    print("1) Trust your local publisher key in Pulse's default store:")
    print(f'   python "{PULSE_EXT_TOOLS / "package_signing.py"}" trust --store "$env:LOCALAPPDATA\\Pulse\\extensions" --public-key "{pub_path}" --fingerprint {fingerprint}')
    print("2) Verify the signed package:")
    print(f'   python "{PULSE_EXT_TOOLS / "pulse_ext.py"}" --pulse "{args.pulse}" verify "{pkg_path}" --signature "{args.output}" --policy "$env:LOCALAPPDATA\\Pulse\\extensions\\signature-policy.json"')
    print("3) Install and enable with the detached signature:")
    print(f'   python "{PULSE_EXT_TOOLS / "pulse_ext.py"}" --pulse "{args.pulse}" install "{pkg_path}" --signature "{args.output}" --allow-native')
    print(f'   python "{PULSE_EXT_TOOLS / "pulse_ext.py"}" --pulse "{args.pulse}" enable community.cad-preview --allow-native')
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
