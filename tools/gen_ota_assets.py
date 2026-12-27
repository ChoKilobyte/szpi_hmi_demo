#!/usr/bin/env python3
"""Build the dual-bank LittleFS image and XAB1 asset OTA bundle.

Image layout (mounted at /assets on device):
  /bank_a/UI_FONT_18.bin, bitmap_font.bin, pet/*.p4i
  /bank_b/...
  /manifest_a.json, /manifest_b.json

Bundle layout (XAB1) for OTA staging of one bank:
  b'XAB1' + u32le(len(manifest_json)) + manifest_json
  + for each entry in manifest.files (in array order):
        u32le(data_size) + data
"""

from __future__ import annotations

import argparse
import hashlib
import json
import struct
import subprocess
from pathlib import Path

import gen_bitmap_font_bin

ASSETS_ABI = 1
PARTITION_SIZE = 0x3EE000  # 4,120,576 B (assets partition in partitions.csv)

PET_NAMES = [
    "idle_00", "idle_01", "idle_02", "idle_03",
    "waiting_00", "waiting_01", "waiting_02", "waiting_03",
    "jumping_00", "jumping_01", "jumping_02", "jumping_03",
]


def sha256_hex(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def find_lfs_python(root: Path, override: str | None) -> str:
    if override:
        return override
    cand = root / ".cache" / "lfs-venv" / "bin" / "python"
    if cand.exists():
        return str(cand)
    return "python3"


def verify_image(img_path: Path, expected: dict[str, bytes], lfs_python: str) -> None:
    code = (
        "import sys, hashlib, littlefs, json\n"
        "img = open(sys.argv[1], 'rb').read()\n"
        "fs = littlefs.LittleFS(block_size=4096, block_count=len(img)//4096, name_max=64,\n"
        "                       read_size=128, prog_size=128, cache_size=512, mount=False)\n"
        "fs.context.buffer[:] = bytearray(img)\n"
        "fs.mount()\n"
        "exp = json.loads(sys.argv[2])\n"
        "for rel, sha in exp.items():\n"
        "    with fs.open(rel, 'rb') as f: data = f.read()\n"
        "    assert hashlib.sha256(data).hexdigest() == sha, ('mismatch', rel)\n"
        "fs.unmount()\n"
    )
    expected_shas = {rel: sha256_hex(data) for rel, data in expected.items()}
    subprocess.run([lfs_python, "-c", code, str(img_path), json.dumps(expected_shas)],
                   check=True)
    print(f"image host-mount verify OK ({len(expected)} files, read/prog=128/128, cache=512)")


def main() -> int:
    root = Path(__file__).resolve().parent.parent
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", type=Path, default=root / "build/ota_assets",
                    help="staging/build output dir (default build/ota_assets)")
    ap.add_argument("--asset-seq", type=int, default=1, help="asset release_seq")
    ap.add_argument("--lfs-python", default=None,
                    help="python with littlefs-python==0.15.0 installed")
    args = ap.parse_args()

    out = args.out.resolve()
    tree = out / "tree"
    if tree.exists():
        import shutil
        shutil.rmtree(tree)
    tree.mkdir(parents=True)

    font18 = (root / "main/fonts/UI_FONT_18.bin").read_bytes()
    bitmap_bin = gen_bitmap_font_bin.build_font_bin()

    files_payload: dict[str, bytes] = {"UI_FONT_18.bin": font18, "bitmap_font.bin": bitmap_bin}
    for name in PET_NAMES:
        files_payload[f"pet/{name}.p4i"] = (root / f"main/assets/pet/{name}.p4i").read_bytes()

    manifest = {
        "schema_version": 1,
        "asset_abi": ASSETS_ABI,
        "release_seq": args.asset_seq,
        "files": [
            {"path": rel, "size": len(data), "sha256": sha256_hex(data)}
            for rel, data in files_payload.items()
        ],
    }
    mjson = json.dumps(manifest, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    if len(mjson) > 8192:
        raise SystemExit(f"asset manifest too large: {len(mjson)}")

    expected_in_image: dict[str, bytes] = {}
    for bank in ("a", "b"):
        bdir = tree / f"bank_{bank}"
        (bdir / "pet").mkdir(parents=True)
        for rel, data in files_payload.items():
            (bdir / rel).write_bytes(data)
            expected_in_image[f"bank_{bank}/{rel}"] = data
        (tree / f"manifest_{bank}.json").write_bytes(mjson)
        expected_in_image[f"manifest_{bank}.json"] = mjson

    # XAB1 bundle for updating one bank over OTA (file order matches manifest.files).
    bundle = bytearray(b"XAB1" + struct.pack("<I", len(mjson)) + mjson)
    for entry in manifest["files"]:
        data = files_payload[entry["path"]]
        bundle += struct.pack("<I", len(data)) + data
    bundle_bytes = bytes(bundle)
    bundle_path = out / f"assets_bundle-{args.asset_seq}.bin"
    bundle_path.write_bytes(bundle_bytes)

    lfs_python = find_lfs_python(root, args.lfs_python)
    img_path = out / "littlefs-assets.bin"
    subprocess.run([
        lfs_python, "-m", "littlefs", "create", str(tree), str(img_path), "-v",
        f"--block-size=4096", f"--fs-size={PARTITION_SIZE}", "--name-max=64",
    ], check=True)

    img_sz = img_path.stat().st_size
    if img_sz != PARTITION_SIZE:
        raise SystemExit(f"image size {img_sz} != partition size {PARTITION_SIZE}")

    verify_image(img_path, expected_in_image, lfs_python)

    raw_per_bank = sum(len(d) for d in files_payload.values()) + len(mjson)
    print(f"per-bank raw: {raw_per_bank} B; two banks + manifests: {raw_per_bank*2} B; partition: {PARTITION_SIZE} B")
    print(f"LittleFS image: {img_path} ({img_sz} B)")
    print(f"XAB1 asset bundle: {bundle_path} size={len(bundle_bytes)} sha256={sha256_hex(bundle_bytes)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
