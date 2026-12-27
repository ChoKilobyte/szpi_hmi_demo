#!/usr/bin/env python3
"""Generate bitmap_font.bin (the 3 qinghua 4bpp bitmap fonts as a LittleFS binary).

Format (little-endian, packed):
  header: magic[4]='UIFB', version u16=1, font_count u16
  font dir entry (16 B each, '<BBHIII'): size u8, line_h u8, pad u16, count u32,
                              glyph_ofs u32, bitmap_ofs u32 (file-absolute)
  per font: count * glyph record (12 B: '<IBBbbB3x'), then packed 4bpp bitmaps
            concatenated in glyph order (NULL bitmap when w==0 or h==0).
"""

from __future__ import annotations

import argparse
import struct
from pathlib import Path

from PIL import ImageFont

import gen_bitmap_font as g

DIR_ENTRY_FMT = "<BBHIII"  # size, line_h, pad, count, glyph_ofs, bitmap_ofs -> 20 B


def build_font_bin() -> bytes:
    dir_entries = bytearray()
    payload = bytearray()
    offset = 8 + struct.calcsize(DIR_ENTRY_FMT) * len(g.FONTS)
    for _name, ttc, size in g.FONTS:
        font = ImageFont.truetype(f"{g.NOTO}/{ttc}", size, index=g.SC_INDEX)
        baseline = -font.getbbox("小", anchor="ls")[1] + 2
        _, descent = font.getmetrics()
        line_h = baseline + descent + 1
        recs = bytearray()
        bmps = bytearray()
        for ch in g.CHARSET:
            cp = ord(ch)
            adv, w, h, xoff, yoff, data = g.glyph_for(font, ch, baseline)
            recs += struct.pack("<IBBbbB3x", cp, w, h, xoff, yoff, adv)
            if data:
                bmps += data
        glyph_ofs = offset
        bitmap_ofs = glyph_ofs + len(recs)
        dir_entries += struct.pack(DIR_ENTRY_FMT, size, line_h, 0, len(g.CHARSET),
                                   glyph_ofs, bitmap_ofs)
        blob = bytes(recs) + bytes(bmps)
        payload += blob
        offset += len(blob)

    return b"UIFB" + struct.pack("<HH", 1, len(g.FONTS)) + bytes(dir_entries) + bytes(payload)


def main() -> int:
    root = Path(__file__).resolve().parent.parent
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", type=Path, default=root / "build/bitmap_font.bin")
    args = ap.parse_args()
    data = build_font_bin()
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(data)
    print(f"wrote {args.out}: {len(data)} B")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
