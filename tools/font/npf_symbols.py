#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# SPDX-FileCopyrightText: 2026 ZYFDroid
# SPDX-License-Identifier: Unlicense
"""扫描 NPF1 镜像的符号覆盖：按 Unicode 区块统计，可打印可直接复制的字符清单，也可出样张 PNG。

配套文档：`ideas_and_exps/FONT_SYMBOLS.md`（可用符号清单与替换行为）。

用法：
  python tools/font/npf_symbols.py spiffs/system.npf                  # 区块统计
  python tools/font/npf_symbols.py spiffs/system.npf --list           # 再打印每区块字符（可直接复制）
  python tools/font/npf_symbols.py spiffs/system.npf --list --txt out.txt
  python tools/font/npf_symbols.py spiffs/system.npf --png tempdir/symbols   # 另出 3 张样张 PNG

说明：
  · 只依赖标准库 + `npf_verify.py` 的解析逻辑；`--png` 需要 Pillow（仓库里其它工具都不用）；
  · **是否"能显示"以位图为准**：box 为 0x0 或整块像素全 0 的字形算"空"（空格、ZWJ 等）；
  · 统计的是 **NPF 本体**；缺少的码位运行期还会走 montserrat_24 与 GMP1 替换规则，
    实际观感见 FONT_SYMBOLS.md §4。
"""
import argparse
import os
import sys
import unicodedata

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from npf_verify import Npf  # noqa: E402

# 关注区间（覆盖字体里所有非 CJK 汉字的"符号/字母/标点"段）。标题只用于打印。
BLOCKS = [
    (0x00A0, 0x00FF, "Latin-1 Supplement"),
    (0x0100, 0x017F, "Latin Extended-A"),
    (0x0180, 0x024F, "Latin Extended-B"),
    (0x0370, 0x03FF, "Greek"),
    (0x0400, 0x04FF, "Cyrillic"),
    (0x2000, 0x206F, "General Punctuation"),
    (0x2070, 0x209F, "Super/Subscripts"),
    (0x20A0, 0x20CF, "Currency Symbols"),
    (0x2100, 0x214F, "Letterlike Symbols"),
    (0x2150, 0x218F, "Number Forms"),
    (0x2190, 0x21FF, "Arrows"),
    (0x2200, 0x22FF, "Mathematical Operators"),
    (0x2300, 0x23FF, "Misc Technical"),
    (0x2460, 0x24FF, "Enclosed Alphanumerics"),
    (0x2500, 0x257F, "Box Drawing"),
    (0x2580, 0x259F, "Block Elements"),
    (0x25A0, 0x25FF, "Geometric Shapes"),
    (0x2600, 0x26FF, "Misc Symbols"),
    (0x2700, 0x27BF, "Dingbats"),
    (0x27C0, 0x27EF, "Misc Math Symbols-A"),
    (0x2900, 0x297F, "Supplemental Arrows-B"),
    (0x2B00, 0x2BFF, "Misc Symbols and Arrows"),
    (0x2E80, 0x2EFF, "CJK Radicals Supplement"),
    (0x3000, 0x303F, "CJK Symbols and Punctuation"),
    (0x3040, 0x309F, "Hiragana"),
    (0x30A0, 0x30FF, "Katakana"),
    (0x3100, 0x312F, "Bopomofo"),
    (0x3200, 0x32FF, "Enclosed CJK"),
    (0x3300, 0x33FF, "CJK Compatibility"),
    (0xFE10, 0xFE1F, "Vertical Forms"),
    (0xFE30, 0xFE4F, "CJK Compatibility Forms"),
    (0xFE50, 0xFE6F, "Small Form Variants"),
    (0xFF00, 0xFFEF, "Halfwidth and Fullwidth Forms"),
    (0x1F000, 0x1F0FF, "Mahjong/Domino/Cards"),
    (0x1F300, 0x1F5FF, "Emoji (pictographs)"),
    (0x1F600, 0x1F64F, "Emoji (faces)"),
    (0x1F900, 0x1F9FF, "Emoji (supplemental)"),
]


def enumerate_cps(npf):
    """从 cmap 表里穷举所有可能命中的码位（不遍历全 Unicode）。"""
    cps = set()
    for c in npf.cmaps:
        start, ln, typ = c["start"], c["len"], c["type"]
        if typ == 2:                       # FORMAT0_TINY：整段连续
            cps.update(range(start, start + ln))
        elif typ == 0:                     # FORMAT0_FULL：ofs==0 表示本子表没有
            for rcp, off in enumerate(c["ofs"]):
                if off or rcp == 0:
                    cps.add(start + rcp)
        else:                              # SPARSE_*：unicode_list
            cps.update(start + key for key in c["uni"])
    return cps


def glyph_info(npf, gid):
    """注意：dsc 里的 bitmap_index 是**相对位图区起点**（bitmap_off）的偏移。"""
    bi, adv, bw, bh, ox, oy = npf.glyph(gid)
    n = (bw * bh * npf.bpp + 7) // 8
    raw = npf.data[npf.bitmap_off + bi:npf.bitmap_off + bi + n]
    return {"bitmap_index": bi, "adv": adv, "w": bw, "h": bh, "ox": ox, "oy": oy, "n": n,
            "drawable": bool(bw and bh and any(raw))}


def decode_bitmap(npf, gid):
    """按 bpp 解码成 0..3 的像素值数组（NPF 位图是连续紧排、无行对齐）。"""
    info = glyph_info(npf, gid)
    bw, bh, bpp = info["w"], info["h"], npf.bpp
    raw = npf.data[npf.bitmap_off + info["bitmap_index"]:
                   npf.bitmap_off + info["bitmap_index"] + info["n"]]
    px = bytearray(bw * bh)
    if bpp == 1:
        for i in range(bw * bh):
            px[i] = (raw[i >> 3] >> (7 - (i & 7))) & 0x1
    elif bpp == 2:
        for i in range(bw * bh):
            px[i] = (raw[i >> 2] >> (6 - 2 * (i & 3))) & 0x3
    elif bpp == 4:
        for i in range(bw * bh):
            px[i] = (raw[i >> 1] >> (0 if i & 1 else 4)) & 0xF
    elif bpp == 8:
        px[:] = raw[:bw * bh]
    else:
        raise SystemExit(f"未支持的 bpp {bpp}")
    return bw, bh, px


def scan(npf):
    """返回 (所有可绘制码位, 空字形码位)。"""
    cps = enumerate_cps(npf)
    drawable, blank = set(), set()
    for cp in cps:
        gid = npf.gid_of(cp)
        if not gid:
            continue
        (drawable if glyph_info(npf, gid)["drawable"] else blank).add(cp)
    return drawable, blank


def print_blocks(npf, drawable, show_list):
    for lo, hi, title in BLOCKS:
        sel = [cp for cp in sorted(drawable) if lo <= cp <= hi]
        print(f"U+{lo:04X}-U+{hi:04X} {title:<32s} {len(sel):3d}")
        if show_list and sel:
            line = ""
            for cp in sel:
                if len(line) + 2 > 96:
                    print("    " + line)
                    line = ""
                line += chr(cp)
            print("    " + line)
            print()


def render_png(npf, drawable, prefix):
    try:
        from PIL import Image, ImageDraw, ImageFont
    except ImportError:
        raise SystemExit("--png 需要 Pillow：pip install pillow")

    scale, cell_w, cell_h, pad, head_h, cols = 2, 62, 70, 10, 26, 16
    font = ImageFont.load_default()
    pages = [
        ("_stars", [(0x2600, 0x26FF, "Misc Symbols (stars, suits, notes, dice)"),
                    (0x2700, 0x27BF, "Dingbats (check, stars, hearts, arrows)"),
                    (0x2B00, 0x2BFF, "Misc Symbols and Arrows (ALL MISSING)")]),
        ("_shapes", [(0x2190, 0x21FF, "Arrows"), (0x25A0, 0x25FF, "Geometric Shapes"),
                     (0x2500, 0x257F, "Box Drawing"), (0x2580, 0x259F, "Block Elements")]),
        ("_cjk", [(0x3000, 0x303F, "CJK Symbols and Punctuation"),
                  (0xFF00, 0xFFEF, "Halfwidth and Fullwidth Forms"),
                  (0x3200, 0x32FF, "Enclosed CJK"), (0x3300, 0x33FF, "CJK Compatibility"),
                  (0x00A0, 0x00FF, "Latin-1 Supplement")]),
    ]
    for suffix, groups in pages:
        prepared = [(lo, hi, t, [cp for cp in sorted(drawable) if lo <= cp <= hi])
                    for lo, hi, t in groups]
        height = pad + sum(head_h + max(1, (len(g) + cols - 1) // cols) * cell_h
                           for _lo, _hi, _t, g in prepared)
        img = Image.new("RGB", (cols * cell_w + 2 * pad, height + pad), (22, 22, 24))
        draw = ImageDraw.Draw(img)
        y = pad
        for lo, hi, title, sel in prepared:
            draw.text((pad, y + 6), f"{title} U+{lo:04X}-{hi:04X}  [{len(sel)}]",
                      fill=(255, 205, 80) if not sel else (130, 190, 255), font=font)
            y += head_h
            if not sel:
                draw.text((pad + 8, y + 8), "-> every char falls back to a replacement glyph",
                          fill=(120, 120, 128), font=font)
                y += 26
                continue
            x = pad
            for cp in sel:
                gid = npf.gid_of(cp)
                info = glyph_info(npf, gid)
                draw.rectangle([x + 1, y + 1, x + cell_w - 2, y + cell_h - 2],
                               outline=(58, 58, 64))
                if info["w"] and info["h"]:
                    bw, bh, px = decode_bitmap(npf, gid)
                    mask = Image.new("L", (bw, bh), 0)
                    mask.putdata([v * 255 // 3 for v in px])
                    mask = mask.resize((bw * scale, bh * scale), Image.NEAREST)
                    img.paste((238, 238, 238), (x + 3, y + 3), mask)
                draw.text((x + 3, y + cell_h - 13), f"{cp:04X}", fill=(115, 115, 122), font=font)
                x += cell_w
                if x + cell_w > cols * cell_w + pad:
                    x = pad
                    y += cell_h
            y += cell_h
        out = prefix + suffix + ".png"
        os.makedirs(os.path.dirname(out) or ".", exist_ok=True)
        img.save(out)
        print(f"样张 {out} {img.size[0]}x{img.size[1]}")


def main():
    ap = argparse.ArgumentParser(description="NPF1 镜像的符号覆盖扫描")
    ap.add_argument("npf")
    ap.add_argument("--list", action="store_true", help="打印每区块的字符（可直接复制）")
    ap.add_argument("--txt", help="把 --list 的内容同时写进该文件")
    ap.add_argument("--png", help="样张输出前缀（如 tempdir/symbols），需 Pillow")
    args = ap.parse_args()

    npf = Npf(open(args.npf, "rb").read())
    drawable, blank = scan(npf)
    print(f"NPF1: {npf.size_px}px bpp{npf.bpp}, 字形 {npf.glyph_count}, cmap {npf.cmap_num}, "
          f"镜像 {npf.total} B")
    print(f"可绘制码位 {len(drawable)}，空字形 {len(blank)}"
          f"（{' '.join(f'U+{c:04X}' for c in sorted(blank)[:20])}{' …' if len(blank) > 20 else ''}）")
    print()

    if args.txt:
        # 复制结果另存一份，避免控制台编码问题
        sel_out = []
        for lo, hi, title in BLOCKS:
            sel = [cp for cp in sorted(drawable) if lo <= cp <= hi]
            sel_out.append(f"U+{lo:04X}-U+{hi:04X} {title} [{len(sel)}]")
            sel_out.append("".join(chr(cp) for cp in sel))
            sel_out.append("")
        os.makedirs(os.path.dirname(args.txt) or ".", exist_ok=True)
        with open(args.txt, "w", encoding="utf-8") as f:
            f.write("\n".join(sel_out))
        print(f"清单写入 {args.txt}")

    print_blocks(npf, drawable, args.list)
    if args.png:
        render_png(npf, drawable, args.png)

    # 缺字清单（只对"已分配"的码位判定，避免把未分配码位算成缺字）
    print("\n各符号段缺失数（仅统计 Unicode 已分配码位）：")
    for lo, hi, title in BLOCKS:
        if not (0x2000 <= lo <= 0x2BFF or lo in (0x20A0, 0x2100, 0x2150, 0x2300, 0x2460)):
            continue
        miss = []
        for cp in range(lo, hi + 1):
            try:
                unicodedata.name(chr(cp))
            except ValueError:
                continue
            if cp not in drawable:
                miss.append(cp)
        print(f"  U+{lo:04X}-{hi:04X} {title:<32s} 缺 {len(miss):3d}"
              + ("" if not miss else "  " + " ".join(chr(c) for c in miss[:24])
                 + (" …" if len(miss) > 24 else "")))


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    main()
