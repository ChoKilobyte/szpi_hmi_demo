#!/usr/bin/env python3
"""Build a signed OTA release directory and detached manifest signature.

Order (per design §5.2):
  build app -> [optional Secure Boot espsecure.py sign_data] -> final .bin
  -> size_bytes + SHA-256 of FINAL .bin -> manifest JSON (raw bytes)
  -> Ed25519 detached signature (64 raw bytes) over exact manifest bytes.

Layout produced under --out (also suitable for static serving / chobist sync):
  firmware.bin (final binary at top for convenience)
  manifest.json, manifest.json.sig
  api/ota/v1/files/<release_seq>/<filename>
  api/ota/v1/files/<release_seq>/<filename>.sig  (copy of manifest sig, optional)

Private key stays outside the repo (default ~/.config/xiaoan-ota/manifest_ed25519.pem).
"""

from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import os
import shutil
import subprocess
from pathlib import Path

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

DEFAULT_KEY = Path.home() / ".config" / "xiaoan-ota" / "manifest_ed25519.pem"


def load_key(path: Path) -> Ed25519PrivateKey:
    if not path.exists():
        raise SystemExit(f"manifest private key not found: {path} (run tools/ota_keygen.py first)")
    key = serialization.load_pem_private_key(path.read_bytes(), password=None)
    if not isinstance(key, Ed25519PrivateKey):
        raise SystemExit("key is not Ed25519")
    return key


def secure_boot_sign(bin_path: Path, sb_key: Path, out_dir: Path) -> Path:
    sb_out = out_dir / (bin_path.stem + "-signed.bin")
    if os.environ.get("IDF_PATH"):
        script = Path(os.environ["IDF_PATH"]) / "components/esptool_py/esptool/espsecure.py"
        py = os.environ.get("PYTHON", "python3")
    else:
        script = Path("/home/chobytes/esp/esp-idf/components/esptool_py/esptool/espsecure.py")
        py = "python3"
    subprocess.run([py, str(script), "sign_data", "--keyfile", str(sb_key),
                    "--output", str(sb_out), str(bin_path)], check=True)
    return sb_out


def main() -> int:
    root = Path(__file__).resolve().parent.parent
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", type=Path, default=root / "build/szpi_hmi_demo.bin")
    ap.add_argument("--seq", type=int, required=True, help="strictly increasing release_seq")
    ap.add_argument("--version", default=None, help="display version (default from --version or release_seq)")
    ap.add_argument("--channel", default="stable")
    ap.add_argument("--security-version", type=int, default=0,
                    help="must match CONFIG_BOOTLOADER_APP_SECURE_VERSION / app_desc secure_version")
    ap.add_argument("--key", type=Path, default=DEFAULT_KEY)
    ap.add_argument("--secure-boot-key", type=Path, default=None,
                    help="optional Secure Boot v2 RSA private key (sign BEFORE hashing)")
    ap.add_argument("--out", type=Path, default=None)
    ap.add_argument("--lan-base", default="http://192.168.0.7:5000")
    ap.add_argument("--vps-base", default="", help="e.g. https://<domain>:62161 (empty omits VPS url)")
    ap.add_argument("--asset-bundle", type=Path, default=None)
    ap.add_argument("--asset-seq", type=int, default=1)
    ap.add_argument("--notes", default="OTA firmware release")
    args = ap.parse_args()

    out = (args.out or (root / f"build/ota_release/{args.seq}")).resolve()
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)

    final_bin = args.bin.resolve()
    if args.secure_boot_key:
        final_bin = secure_boot_sign(final_bin, args.secure_boot_key, out)
    data = final_bin.read_bytes()
    if len(data) > 0x600000:
        raise SystemExit(f"firmware size {len(data)} exceeds 6 MiB OTA slot")

    version = args.version or f"seq{args.seq}"
    fname = f"xiaoan-{version}-seq{args.seq}.bin"
    files_dir = out / "api/ota/v1/files" / str(args.seq)
    files_dir.mkdir(parents=True)
    (files_dir / fname).write_bytes(data)
    shutil.copyfile(final_bin, out / "firmware.bin")

    def file_urls(name: str) -> list[str]:
        urls = []
        lan = args.lan_base.rstrip("/")
        if lan:
            urls.append(f"{lan}/api/ota/v1/files/{args.seq}/{name}")
        vps = args.vps_base.rstrip("/")
        if vps:
            urls.append(f"{vps}/api/ota/v1/files/{args.seq}/{name}")
        return urls

    sha_hex = hashlib.sha256(data).hexdigest()
    manifest = {
        "schema_version": 1,
        "product": "xiaoan-esp32s3",
        "hardware_rev": "szpi-s3-n16r8",
        "partition_layout": "ota6m-assets-v1",
        "channel": args.channel,
        "release_seq": args.seq,
        "version": version,
        "build_id": f"{version}+seq{args.seq}",
        "security_version": args.security_version,
        "manifest_key_id": "release-2026-a",
        "size_bytes": len(data),
        "sha256": sha_hex,
        "urls": file_urls(fname),
        "released_at": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "notes": args.notes,
    }

    if args.asset_bundle:
        bdata = args.asset_bundle.read_bytes()
        bname = f"assets_bundle-{args.asset_seq}.bin"
        bdir = out / "api/ota/v1/files" / str(args.asset_seq)
        bdir.mkdir(parents=True, exist_ok=True)
        (bdir / bname).write_bytes(bdata)
        manifest["assets"] = {
            "abi": 1,
            "release_seq": args.asset_seq,
            "size_bytes": len(bdata),
            "sha256": hashlib.sha256(bdata).hexdigest(),
            "urls": file_urls(bname),
        }

    mbytes = json.dumps(manifest, ensure_ascii=False, indent=2).encode("utf-8")
    key = load_key(args.key.resolve())
    sig = key.sign(mbytes)
    assert len(sig) == 64

    (out / "manifest.json").write_bytes(mbytes)
    (out / "manifest.json.sig").write_bytes(sig)
    (files_dir / "manifest.json").write_bytes(mbytes)
    (files_dir / "manifest.json.sig").write_bytes(sig)

    pub_hex = key.public_key().public_bytes(serialization.Encoding.Raw,
                                            serialization.PublicFormat.Raw).hex()
    print(f"release output: {out}")
    print(f"firmware: {fname} size={len(data)} sha256={sha_hex}")
    print(f"manifest.json ({len(mbytes)} B) + manifest.json.sig (64 B), pubkey={pub_hex}")
    print("sync contents of this dir to chobist release root / VPS relay target.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
