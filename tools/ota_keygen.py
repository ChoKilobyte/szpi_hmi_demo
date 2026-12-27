#!/usr/bin/env python3
"""Generate or inspect an Ed25519 manifest signing keypair outside the repo.

Private key default: ~/.config/xiaoan-ota/manifest_ed25519.pem (chmod 0600).
Never writes a private key into the project tree. Prints the 64-hex public key
to put into CONFIG_HMI_OTA_MANIFEST_PUBKEY (or NVS ota_state.pubkey).
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path

from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

DEFAULT_KEY = Path.home() / ".config" / "xiaoan-ota" / "manifest_ed25519.pem"


def load_or_create(path: Path) -> tuple[Ed25519PrivateKey, bytes]:
    if path.exists():
        key = serialization.load_pem_private_key(path.read_bytes(), password=None)
        if not isinstance(key, Ed25519PrivateKey):
            raise SystemExit(f"{path} is not an Ed25519 private key")
    else:
        path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        os.chmod(path.parent, 0o700)
        key = Ed25519PrivateKey.generate()
        pem = key.private_bytes(serialization.Encoding.PEM,
                                serialization.PrivateFormat.PKCS8,
                                serialization.NoEncryption())
        fd = os.open(str(path), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "wb") as f:
            f.write(pem)
        os.chmod(path, 0o600)
        print(f"generated new Ed25519 private key: {path}")
    pub = key.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)
    return key, pub


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--key", type=Path, default=DEFAULT_KEY)
    args = ap.parse_args()
    _, pub = load_or_create(args.key)
    pub_hex = pub.hex()
    args.key.with_suffix(".pub.hex").write_text(pub_hex + "\n", encoding="ascii")
    print(f"public key hex: {pub_hex}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
