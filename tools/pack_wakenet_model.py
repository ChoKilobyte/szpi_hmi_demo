#!/usr/bin/env python3
import argparse
import os
import shutil
import sys


def main():
    ap = argparse.ArgumentParser(description="Pack one esp-sr WakeNet model into srmodels.bin")
    ap.add_argument("--esp-sr-dir", required=True)
    ap.add_argument("--model-name", required=True)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    model_src = os.path.join(args.esp_sr_dir, "model", "wakenet_model", args.model_name)
    if not os.path.isdir(model_src):
        raise SystemExit(f"WakeNet model not found: {model_src}")

    stage_root = os.path.join(os.path.dirname(os.path.abspath(args.out)), "wake_model_stage")
    if os.path.exists(stage_root):
        shutil.rmtree(stage_root)
    os.makedirs(stage_root)
    shutil.copytree(model_src, os.path.join(stage_root, args.model_name))

    sys.dont_write_bytecode = True
    sys.path.insert(0, os.path.join(args.esp_sr_dir, "model"))
    from pack_model import pack_models

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    pack_models(stage_root, args.out)
    size = os.path.getsize(args.out)
    print(f"Packed WakeNet model {args.model_name}: {size} bytes -> {args.out}")


if __name__ == "__main__":
    main()
