#!/usr/bin/env python3
"""Subset main/font_alipuhui20.c without needing the original TTF or lv_font_conv.

Reads the LVGL fmt_txt C arrays (glyph_bitmap, glyph_dsc, cmaps), keeps ASCII,
punctuation/icons and all characters found in main/*.c string literals plus a
curated set of common Chinese characters, and emits a compact font defining
`font_alipuhui20`. The original 5.49 MB C file stays in the tree as source
material but is no longer compiled into the firmware.
"""

from __future__ import annotations

import argparse
import re
from pathlib import Path

EXTRA = "…·：，。！？、°›♪%+-×÷—～「」『』【】《》〈〉（）［］｛｝【】￥€£§№※→←↑↓±≤≥≠∞√"
# Common Chinese characters (GB2312 level-1 common core subset, supplemented by
# sensor/appliance/network/OTA vocabulary) for dynamic device names and errors.
COMMON_CJK = (
    "的一是不了人我在有他这为之大来以个中上们到说国和地也子时道出而要于就下得可你年生自会那后能对着事其里所去行过家十用发天如然作方成者多日都三小军二无同么经法当起与好看学进种将还分此心前面又定见只主没公从"
    "理名点气工向命感老入情头间因长明样外现面间四结话美些机很并内物新动合数全开体已实再务把让活意最力与建化本加它门相正想听位信间被法由低边平得青文市风联张花但常作原种候装共哪子太安应即较做度水代任期电"
    "几眼十房场有北或声问两住色重马东联每钱告坐更己海展费语管离放高女少第节科轻收万根底积围注源两满采维处高例电表计温湿度光照亮暗窗帘灯插座净化器风扇空调烟雾门锁开关在线离线连接失败成功超时密码网络"
    "信号强弱电量充电音量亮度自动手动更新升级版本下载安装重启稍后确认取消检查错误异常资源缺少损坏校验签名验证回滚槽位分区当前目标进度请稍候设备名称型号序列号状态详情系统设置固件服务器云端局域网"
    "小安青花瓷快捷控制米家音乐空气质量二氧化碳甲醛苯湿度温度光照传感器人体存在移动报警告警烟雾燃气水浸门窗状态未知正常良好一般较差差优中良差注意事项升级中请勿断电保持网络畅通正在下载固件"
    "正在校验写入资源准备重启立即稍后已完成失败原因存储空间不足签名无效不兼容安全版本过低资源包错误字体缺失宠物帧缺失正在回滚已回滚升级完成"
)


def parse_c_array(text: str, decl_regex: str) -> str:
    m = re.search(decl_regex + r"\s*=\s*\{", text)
    if not m:
        raise SystemExit(f"array not found: {decl_regex}")
    start = text.index("{", m.start())
    depth = 0
    for i in range(start, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[start + 1:i]
    raise SystemExit(f"unterminated array: {decl_regex}")


def parse_uint_list(body: str) -> list[int]:
    return [int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]+", body)]


def parse_font(src: str):
    bitmap_hex = parse_uint_list(parse_c_array(src, r"glyph_bitmap\[\]"))
    glyph_bitmap = bytes(bitmap_hex)

    dsc_body = parse_c_array(src, r"glyph_dsc\[\]")
    dscs = []
    for m in re.finditer(
        r"\{\.bitmap_index\s*=\s*(\d+),\s*\.adv_w\s*=\s*(\d+),\s*\.box_w\s*=\s*(\d+),\s*"
        r"\.box_h\s*=\s*(\d+),\s*\.ofs_x\s*=\s*(-?\d+),\s*\.ofs_y\s*=\s*(-?\d+)\}",
        dsc_body,
    ):
        dscs.append(tuple(int(g) for g in m.groups()))
    if not dscs:
        raise SystemExit("glyph_dsc parse failed")

    ulist_vars = {}
    for m in re.finditer(r"static\s+const\s+uint16_t\s+(unicode_list_\d+)\[\]\s*=\s*\{([^}]*)\};", src):
        ulist_vars[m.group(1)] = parse_uint_list(m.group(2))
    gofs_vars = {}
    for m in re.finditer(r"static\s+const\s+uint(?:8|16)_t\s+(glyph_id_ofs_list_\d+)\[\]\s*=\s*\{([^}]*)\};", src):
        gofs_vars[m.group(1)] = [int(x, 0) for x in re.findall(r"0x[0-9a-fA-F]+|\d+", m.group(2))]

    cp_to_gid: dict[int, int] = {}
    cmaps_block = re.search(r"static\s+const\s+lv_font_fmt_txt_cmap_t\s+cmaps\[\]\s*=\s*\{(.*?)\n\};", src, re.S)
    if not cmaps_block:
        raise SystemExit("cmaps not found")
    for cm in re.finditer(r"\{(.*?)\}", cmaps_block.group(1), re.S):
        blk = cm.group(1)
        rs = int(re.search(r"\.range_start\s*=\s*(\d+)", blk).group(1))
        rl = int(re.search(r"\.range_length\s*=\s*(\d+)", blk).group(1))
        gs = int(re.search(r"\.glyph_id_start\s*=\s*(\d+)", blk).group(1))
        ll = int(re.search(r"\.list_length\s*=\s*(\d+)", blk).group(1))
        ul_m = re.search(r"\.unicode_list\s*=\s*(\w+|NULL)", blk).group(1)
        go_m = re.search(r"\.glyph_id_ofs_list\s*=\s*(\w+|NULL)", blk).group(1)
        typ = re.search(r"\.type\s*=\s*(\w+)", blk).group(1)
        if "FORMAT0" in typ:
            for rcp in range(rl):
                gid = gs + rcp
                if go_m != "NULL":
                    gid = gs + gofs_vars[go_m][rcp]
                if gid < len(dscs):
                    cp_to_gid[rs + rcp] = gid
        else:
            ulist = ulist_vars[ul_m]
            for i in range(ll):
                gid = gs + i
                if go_m != "NULL":
                    gid = gs + gofs_vars[go_m][i]
                cp = rs + ulist[i]
                if gid < len(dscs):
                    cp_to_gid[cp] = gid
    return glyph_bitmap, dscs, cp_to_gid


def main() -> int:
    root = Path(__file__).resolve().parent.parent
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", type=Path, default=root / "main/font_alipuhui20.c")
    ap.add_argument("--out", type=Path, default=root / "main/font_alipuhui20_small.c")
    ap.add_argument("--max-chars", type=int, default=2100)
    args = ap.parse_args()

    bitmap, dscs, cp_to_gid = parse_font(args.src.read_text(encoding="utf-8"))

    ui_chars: set[int] = set()
    for path in sorted((root / "main").glob("*.c")):
        if path.name in ("font_alipuhui20.c", "font_alipuhui20_small.c", "ui_bitmap_font_data.c"):
            continue
        text = path.read_text(encoding="utf-8", errors="ignore")
        for cp in text:
            if ord(cp) >= 0x80:
                ui_chars.add(ord(cp))

    base = set(range(0x20, 0x7F)) | {ord(c) for c in EXTRA} | ui_chars
    selected = {cp for cp in base if cp in cp_to_gid}
    pool = [cp for cp in sorted({ord(c) for c in COMMON_CJK}) if cp in cp_to_gid and cp not in selected]
    selected.update(pool[: max(0, args.max_chars - len(selected))])
    cps = sorted(selected)

    offsets = []
    for cp in cps:
        gid = cp_to_gid[cp]
        bidx = dscs[gid][0]
        end = dscs[gid + 1][0] if gid + 1 < len(dscs) else len(bitmap)
        offsets.append((cp, gid, bidx, end))
    bitmap_bytes = sum(e - b for _, _, b, e in offsets)

    lines = [
        "/* Auto-generated by tools/subset_alipuhui20.py -- do not edit. */",
        "/* Small fallback subset of font_alipuhui20 (20 px, 4 bpp). */",
        '#include "lvgl.h"',
        "",
        "static const uint8_t glyph_bitmap[] = {",
    ]
    blob = bytearray()
    new_dsc = []
    for cp, gid, b0, b1 in offsets:
        new_dsc.append((len(blob), *dscs[gid][1:]))
        blob.extend(bitmap[b0:b1])
        if len(blob) % 32 == 0 or (cp == cps[-1]):
            pass
    for i in range(0, len(blob), 16):
        chunk = blob[i:i + 16]
        suffix = "" if i + 16 >= len(blob) else ","
        lines.append(",".join(f"0x{b:02x}" for b in chunk) + suffix)
    lines += ["};", "", "static const lv_font_fmt_txt_glyph_dsc_t glyph_dsc[] = {"]
    lines.append("    {.bitmap_index = 0, .adv_w = 0, .box_w = 0, .box_h = 0, .ofs_x = 0, .ofs_y = 0},")
    for bidx, adv, w, h, ox, oy in new_dsc:
        lines.append(f"    {{.bitmap_index = {bidx}, .adv_w = {adv}, .box_w = {w}, .box_h = {h}, .ofs_x = {ox}, .ofs_y = {oy}}},")
    lines.append("};")

    # Group into SPARSE_TINY cmaps with span <= 60000 and contiguous glyph ids.
    groups: list[list[int]] = []
    for cp in cps:
        if not groups or cp - groups[-1][0] > 60000 or len(groups[-1]) >= 60000:
            groups.append([cp])
        else:
            groups[-1].append(cp)

    cmap_entries = []
    gid_base = 1
    for gi, grp in enumerate(groups):
        rs = grp[0]
        vals = [cp - rs for cp in grp]
        lines += ["", f"static const uint16_t unicode_list_{gi}[] = {{",
                  ", ".join(f"0x{v:x}" for v in vals), "};"]
        cmap_entries.append(
            f"    {{.range_start = {rs}, .range_length = {grp[-1] - rs + 1}, .glyph_id_start = {gid_base}, "
            f".unicode_list = unicode_list_{gi}, .glyph_id_ofs_list = NULL, .list_length = {len(grp)}, "
            ".type = LV_FONT_FMT_TXT_CMAP_SPARSE_TINY},"
        )
        gid_base += len(grp)

    lines += ["", "static const lv_font_fmt_txt_cmap_t cmaps[] = {"] + cmap_entries + ["};"]
    lines += [
        "",
        "static const lv_font_fmt_txt_dsc_t font_dsc = {",
        "    .glyph_bitmap = glyph_bitmap,",
        "    .glyph_dsc = glyph_dsc,",
        "    .cmaps = cmaps,",
        "    .kern_dsc = NULL,",
        "    .kern_scale = 0,",
        f"    .cmap_num = {len(groups)},",
        "    .bpp = 4,",
        "    .kern_classes = 0,",
        "    .bitmap_format = 0,",
        "    .cache = NULL,",
        "};",
        "",
        "const lv_font_t font_alipuhui20 = {",
        "    .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt,",
        "    .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,",
        "    .line_height = 28,",
        "    .base_line = 6,",
        "    .subpx = LV_FONT_SUBPX_NONE,",
        "    .underline_position = -1,",
        "    .underline_thickness = 1,",
        "    .dsc = &font_dsc,",
        "    .fallback = NULL,",
        "    .user_data = NULL,",
        "};",
        "",
    ]
    args.out.write_text("\n".join(lines), encoding="utf-8")
    approx_rodata = len(blob) + len(new_dsc) * 12 + len(cps) * 2 + len(groups) * 24
    print(f"wrote {args.out}: glyphs={len(cps)} bitmap={len(blob)} B approx_rodata={approx_rodata} B")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
