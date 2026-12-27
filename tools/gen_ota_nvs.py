#!/usr/bin/env python3
"""Generate a 24 KiB NVS image carrying OTA provisioning keys (Token / VPS URL).

Uses IDF's nvs_partition_gen.py. Output partition size 0x6000 matches
partitions.csv nvs@0x9000.

WARNING: writing this binary to 0x9000 replaces the whole NVS partition.
Use on initial provisioning (before Wi-Fi credentials are stored or with NVS
backed up and restored), or merge keys with an NVS backup first.

Example:
  python3 tools/gen_ota_nvs.py --token <per-device-token> \
      --vps-url https://<domain>:62161 --cur-seq 1 --out build/ota_nvs.bin
  esptool.py --chip esp32s3 -p PORT write_flash 0x9000 build/ota_nvs.bin
"""

from __future__ import annotations

import argparse
import os
import subprocess
from pathlib import Path


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--token", default="", help="per-device VPS Bearer token (namespace ota_sec)")
    ap.add_argument("--vps-url", default="", help="NVS ota_state.vps_url override")
    ap.add_argument("--pubkey", default="", help="NVS ota_state.pubkey hex override")
    ap.add_argument("--cur-seq", type=int, default=None)
    ap.add_argument("--out", type=Path, default=Path("build/ota_nvs.bin"))
    args = ap.parse_args()

    idf = Path(os.environ.get("IDF_PATH", "/home/chobytes/esp/esp-idf"))
    gen = idf / "components/nvs_flash/nvs_partition_generator/nvs_partition_gen.py"
    if not gen.exists():
        raise SystemExit(f"nvs_partition_gen.py not found at {gen}")

    import csv, io
    buf = io.StringIO()
    w = csv.writer(buf)
    w.writerow(["key", "type", "encoding", "value"])
    if args.token:
        w.writerow(["ota_sec", "namespace", "", ""])
        w.writerow(["token", "data", "string", args.token])
    w.writerow(["ota_state", "namespace", "", ""])
    if args.vps_url:
        w.writerow(["vps_url", "data", "string", args.vps_url])
    if args.pubkey:
        w.writerow(["pubkey", "data", "string", args.pubkey])
    if args.cur_seq is not None:
        w.writerow(["cur_seq", "data", "u32", args.cur_seq])

    args.out.parent.mkdir(parents=True, exist_ok=True)
    csv_path = args.out.with_suffix(".csv")
    csv_path.write_text(buf.getvalue(), encoding="utf-8")
    import glob, importlib.util, sys
    py = sys.executable
    if importlib.util.find_spec("esp_idf_nvs_partition_gen") is None:
        cands = sorted(glob.glob(str(Path.home() / ".espressif/python_env/idf6.0_py*/bin/python")))
        if not cands:
            raise SystemExit("IDF python env with esp_idf_nvs_partition_gen not found; run with IDF export.sh env")
        py = cands[-1]
    subprocess.run([py, str(gen), "generate", str(csv_path), str(args.out), "0x6000"],
                   check=True)
    print(f"wrote {args.out} (0x6000 B); CSV saved at {csv_path} (contains token - keep private)")


if __name__ == "__main__":
    raise SystemExit(main())
