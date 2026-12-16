#!/usr/bin/env python3
"""Convert 龙娘素材 RGBA PNG frames into P4I1 (256-colour + RLE) assets.

The source frames are 192x208 with an opaque black background.  The Apple
home mockup places a 112x121 pet on a pure black Hero stage, so the frames are
pre-scaled here (Lanczos), quantised to <=256 colours and RLE packed.  The
black background is kept as palette colour 0-ish: on the Hero it merges with
the #000 stage, no alpha/抠图 needed.

P4I1 layout (see main/pet_p4_image.h):
    "P4I1" | u8 w | u8 h | u8 reserved=1 | u8 encoding=0 | u32 LE total
    256 * RGBA palette
    RLE runs: tag byte, len=(tag&127)+1
              tag & 0x80 -> 1 literal palette index repeated len times
              else       -> len literal palette indices follow
"""

from __future__ import annotations

import argparse
import struct
from pathlib import Path

import numpy as np
from PIL import Image

FRAME_DIR = Path("/home/chobytes/毕业设计/毕业设计esp32/龙娘素材/frames")
DEFAULT_OUT = Path(__file__).resolve().parent.parent / "main" / "assets" / "pet"
TARGET = (112, 121)
MAX_BYTES = 100000

# (group, frame glob, expected count) -- keep the groups the Apple home uses.
# The 10 MB factory partition is nearly full (legacy 5.4 MB CJK fallback font
# + 1.2 MB UI font + old GIF assets).  The Apple home keeps the three groups
# that matter for the demo: idle, listening/thinking and the double-tap jump.
# Offline/speaking reuse idle with a dim/blue-ring treatment.
GROUPS = [
    ("idle", 4),
    ("waiting", 4),
    ("jumping", 4),
]


def rle_encode(indices: np.ndarray) -> bytes:
    out = bytearray()
    n = len(indices)
    i = 0
    while i < n:
        v = int(indices[i])
        j = i + 1
        while j < n and j - i < 128 and int(indices[j]) == v:
            j += 1
        out.append(0x80 | (j - i - 1))
        out.append(v)
        i = j
    return bytes(out)


def encode_frame(png: Path) -> bytes:
    im = Image.open(png).convert("RGB").resize(TARGET, Image.LANCZOS)
    q = im.quantize(colors=256, method=Image.MEDIANCUT, dither=Image.NONE)
    indices = np.asarray(q, dtype=np.uint8).reshape(-1)

    palette = q.getpalette() or []
    palette = (palette + [0] * (256 * 3))[: 256 * 3]
    rgba = bytearray()
    for i in range(256):
        r, g, b = palette[i * 3 : i * 3 + 3]
        rgba += bytes((r, g, b, 255))

    rle = rle_encode(indices)
    total = 12 + len(rgba) + len(rle)
    if total > MAX_BYTES:
        raise ValueError(f"{png.name}: {total} B exceeds P4I limit {MAX_BYTES}")
    header = b"P4I1" + bytes((TARGET[0], TARGET[1], 1, 0)) + struct.pack("<I", total)
    return header + bytes(rgba) + rle


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--frames", type=Path, default=FRAME_DIR)
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT)
    args = ap.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)

    total = 0
    for group, expected in GROUPS:
        files = sorted(args.frames.glob(f"{group}_*.png"))[:expected]
        if len(files) != expected:
            raise SystemExit(f"{group}: expected {expected} frames, got {len(files)}")
        for idx, png in enumerate(files):
            blob = encode_frame(png)
            dst = args.out / f"{group}_{idx:02d}.p4i"
            dst.write_bytes(blob)
            total += len(blob)
            print(f"{dst.relative_to(args.out.parent.parent)}: {len(blob)} B")
    print(f"total {total} B / {total / 1024:.1f} KiB")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
