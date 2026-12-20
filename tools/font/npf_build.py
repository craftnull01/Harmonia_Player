#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# SPDX-FileCopyrightText: 2026 ZYFDroid
# SPDX-License-Identifier: Unlicense
"""字体打包（纯 Python）：`assets/font/system.ttf` + `assets/icons/*.png` → NPF1 镜像。

一条命令做完：
  1. 把固定源字体 `assets/font/system.ttf` 的全部 cmap 码位栅格化成 24px / 2bpp 字形；
  2. 把 `assets/icons/*.png` 烘成 PUA 码位（默认 U+E000 起）的图标字形，并生成
     "图片名 → 码位" 的 C 头文件 `main/core/fonts/font_icons.h`（代码里用宏引用）；
  3. 组装 NPF1 镜像（16B/字形 dsc + cmap 子表 + 紧排位图）；
  4. 编译 `spiffs/font_replacement.csv` 成 GMP1 替换规则段（复用 `npf_set_map.py`）；
  5. 自检（每个码位都能查到、位图不越界）+ 报告被新字形遮蔽的规则。

依赖：**Pillow**（光栅化内部就是 FreeType，与 lv_font_conv 同一套引擎）。不需要 Node。

用法：
  python tools/font/npf_build.py                          # 生成 spiffs/system.npf（含图标）
  python tools/font/npf_build.py --out tempdir/t.npf --sample 2000   # 子集快速验证
  python tools/font/npf_build.py --no-icons               # 只烘字体，不动图标/头文件

设计/实测见 `ideas_and_exps/FONT_PIPELINE_PYTHON.md`；符号覆盖见 `FONT_SYMBOLS.md`。
"""
import argparse
import os
import struct
import sys
import time
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import npf_icons  # noqa: E402
import npf_set_map  # noqa: E402  规则段复用现有实现，保证与运行期完全一致
from npf_verify import Npf  # noqa: E402
from ttf_min import Ttf, contiguous_runs  # noqa: E402

try:
    from PIL import Image, ImageFont
except ImportError:  # pragma: no cover
    raise SystemExit("需要 Pillow：pip install pillow")

# ── 固定路径（不提供参数：源字体就这一份，避免"这次用哪个字体"的隐性状态）─────
BASE_TTF = "assets/font/system.ttf"                    # 唯一的源字体（当前：方正兰亭黑）
ICONS_DIR = "assets/icons"                             # 图标 PNG 目录
ICON_MAP = "assets/icons/icons.csv"                    # 图片名 → 码位 的分配记录
ICON_HEADER = "main/core/fonts/font_icons.h"           # 生成给代码引用的头文件
ICON_BASE_CP = 0xE000                                  # 图标码位起点（PUA，基础字库/图标字体均不占）

# ── NPF1 布局常量（与 bin_font_prebake.py / font_npf.c 一一对应）──────────────
NPF_MAGIC = b"NPF1"
NPF_VERSION = 1
NPF_HDR_SIZE = 64
NPF_FACE_SIZE = 48
NPF_CMAP_SIZE = 20
FACE_FMT = "<HBBHBxIIIIIIIhhBbBxHxx"     # 必须与 prebake / font_npf.c 一致
CMAP_FMT = "<IHHIIHBB"
NOFF = 0xFFFFFFFF

CMAP_FULL = 0     # FORMAT0_FULL：u8 ofs 列表，0 = 该码位没有字形
CMAP_SPARSE = 1   # SPARSE_FULL：u16 unicode_list + u16 ofs 列表
CMAP_TINY = 2     # FORMAT0_TINY：连续，无列表（最省）

MAX_CMAPS = 160   # face.cmap_num 是 u8（≤255）；运行期 cmap 结构体 24B/条（内部 RAM），
                  # 所以宁可多合并几条（每条约 +几十~几百 B flash），也不要把 RAM 撑大。
                  # 权衡数据见 ideas_and_exps/FONT_PIPELINE_PYTHON.md §4.3。
BPP = 2           # font_npf.c 固定按 bpp2 取位图，不能改

# 8bit → 2bit 量化（四舍五入到 0..3，等价于 lv_font_conv 的 bpp2 取整）
QUANT = bytes((v * 3 + 127) // 255 for v in range(256))


# ── 字体字形栅格化 ──────────────────────────────────────────────────────────
def rasterize(font, ch):
    """栅格化一个字符为 LVGL 字形。

    adv_w 是 1/16 px 定点；ofs_y 是"位图底边相对基线"（正 = 基线以上，负 = 以下）；
    box 是 2bpp 量化后墨迹的紧裁剪框（与镜像里 glyph_dsc 的语义一致）。
    返回 w == 0 表示整字空白（空格/零宽符），只有 advance。
    """
    try:
        bbox = font.getbbox(ch, anchor="ls")          # 相对基线原点，y 向下为正
        core = font.getmask(ch, mode="L", anchor="ls")
    except Exception:
        return None
    if core is None:
        return None
    w, h = core.size
    adv = round(font.getlength(ch) * 16)
    if w <= 0 or h <= 0:
        return {"adv": adv, "w": 0, "h": 0, "ox": 0, "oy": 0, "px": b""}

    q = Image.frombytes("L", (w, h), bytes(core)).point(QUANT)   # 值域 0..3
    box = q.getbbox()                                 # 量化后墨迹框（None = 全空）
    if box is None:
        return {"adv": adv, "w": 0, "h": 0, "ox": 0, "oy": 0, "px": b""}
    x0, y0, x1, y1 = box
    return {
        "adv": adv,
        "w": x1 - x0,
        "h": y1 - y0,
        "ox": bbox[0] + x0,          # 笔位 → 位图左边
        "oy": -(bbox[1] + y1),       # 位图底边相对基线（翻成 LVGL 的向上为正）
        "px": q.crop(box).tobytes(),
    }


def pack2(px):
    """2bpp 打包：每字节 4 像素、MSB first，行间不补齐（与镜像格式一致）。"""
    out = bytearray((len(px) + 3) // 4)
    for i, v in enumerate(px):
        out[i >> 2] |= v << (6 - 2 * (i & 3))
    return bytes(out)


# ── cmap 规划：优先 FORMAT0_TINY；超过 u8 上限时按"最便宜的合并"削到上限 ──────
def plan_cmaps(cps, max_cmaps=MAX_CMAPS):
    runs = contiguous_runs(cps)
    groups = [{"lo": lo, "hi": lo + n - 1, "cps": list(range(lo, lo + n)), "type": CMAP_TINY}
              for lo, n in runs]

    def cost(g):
        if g["type"] == CMAP_TINY:
            return 0
        return min(g["hi"] - g["lo"] + 1, 4 * len(g["cps"]))

    while len(groups) > max_cmaps:
        best = None
        for i in range(len(groups) - 1):
            a, b = groups[i], groups[i + 1]
            span = b["hi"] - a["lo"] + 1
            if span > 65535:        # range_length 是 u16，跨不过去
                continue
            n = len(a["cps"]) + len(b["cps"])
            extra = min(span, 4 * n) - cost(a) - cost(b)
            if best is None or extra < best[0]:
                best = (extra, i)
        if best is None:
            break
        a, b = groups[best[1]], groups[best[1] + 1]
        span = b["hi"] - a["lo"] + 1
        n = len(a["cps"]) + len(b["cps"])
        groups[best[1]:best[1] + 2] = [{
            "lo": a["lo"], "hi": b["hi"], "cps": a["cps"] + b["cps"],
            "type": CMAP_FULL if (span <= 255 and n <= 256) else CMAP_SPARSE}]
    return groups


# ── 组装 ────────────────────────────────────────────────────────────────────
def build_image(glyphs, cps, line_height, base_line, size_px, ul_pos, ul_thk, kern_scale,
                max_cmaps=MAX_CMAPS):
    """glyphs 与 cps 等长；gid = 下标 + 1（gid0 留空字形）。"""
    glyph_count = 1 + len(glyphs)
    dsc_off = NPF_HDR_SIZE + NPF_FACE_SIZE
    cmap_off = dsc_off + glyph_count * 16

    gid_of = {cp: i + 1 for i, cp in enumerate(cps)}
    groups = plan_cmaps(cps, max_cmaps)
    lists_off = cmap_off + len(groups) * NPF_CMAP_SIZE

    lists = bytearray()
    recs = bytearray()
    for g in groups:
        gid_start = gid_of[g["cps"][0]]
        u_off = o_off = NOFF
        list_len = 0
        if g["type"] == CMAP_SPARSE:
            u_off = lists_off + len(lists)
            lists += struct.pack("<" + "H" * len(g["cps"]),
                                 *[(cp - g["lo"]) & 0xFFFF for cp in g["cps"]])
            lists += b"\x00" * (len(lists) % 2)
            o_off = lists_off + len(lists)
            lists += struct.pack("<" + "H" * len(g["cps"]),
                                 *[(gid_of[cp] - gid_start) & 0xFFFF for cp in g["cps"]])
            lists += b"\x00" * (len(lists) % 2)
            list_len = len(g["cps"])
        elif g["type"] == CMAP_FULL:
            span = g["hi"] - g["lo"] + 1
            ofs = bytearray(span)
            for cp in g["cps"]:
                ofs[cp - g["lo"]] = gid_of[cp] - gid_start   # plan_cmaps 保证 ≤ 255
            o_off = lists_off + len(lists)
            lists += bytes(ofs)
            lists += b"\x00" * (len(lists) % 2)
            list_len = span
        recs += struct.pack(CMAP_FMT, g["lo"], g["hi"] - g["lo"] + 1, gid_start,
                            u_off, o_off, list_len, g["type"], 0)

    bitmap_off = lists_off + len(lists)
    pad = (4 - bitmap_off % 4) % 4
    lists += b"\x00" * pad
    bitmap_off += pad

    dscs = bytearray(struct.pack("<IIHHhh", 0, 0, 0, 0, 0, 0))    # gid0
    blob = bytearray()
    for g in glyphs:
        dscs += struct.pack("<IIHHhh", len(blob), g["adv"], g["w"], g["h"], g["ox"], g["oy"])
        if g["px"]:
            blob += pack2(g["px"])

    face = struct.pack(FACE_FMT, size_px, BPP, len(groups), 0, 0,
                       glyph_count, dsc_off, cmap_off, lists_off, bitmap_off, len(blob),
                       0, line_height, base_line, 0, ul_pos, ul_thk, kern_scale)
    assert len(face) == NPF_FACE_SIZE, len(face)

    header = struct.pack("<4sHHHHI", NPF_MAGIC, NPF_VERSION, 1, 0, size_px, 0)
    header = header.ljust(NPF_HDR_SIZE, b"\x00")

    out = bytearray(header + face + bytes(dscs) + bytes(recs) + bytes(lists) + bytes(blob))
    struct.pack_into("<I", out, 16, len(out))
    struct.pack_into("<I", out, 12, zlib.crc32(bytes(out[NPF_HDR_SIZE:])) & 0xFFFFFFFF)
    return out


# ── 自检 / 体检 ─────────────────────────────────────────────────────────────
def validate(path, cps):
    npf = Npf(open(path, "rb").read())
    bad = []
    if npf.glyph_count != 1 + len(cps):
        bad.append(f"glyph_count {npf.glyph_count} != {1 + len(cps)}")
    if npf.cmap_num > 255:
        bad.append(f"cmap_num {npf.cmap_num} 超过 u8")
    for cp in cps:
        gid = npf.gid_of(cp)
        if not gid:
            bad.append(f"U+{cp:04X} 查不到 gid")
            continue
        bi, _adv, w, h, _ox, _oy = npf.glyph(gid)
        n = (w * h * npf.bpp + 7) // 8
        if bi + n > npf.bitmap_size:
            bad.append(f"U+{cp:04X} 位图越界")
    if bad:
        raise SystemExit("自检失败：\n  " + "\n  ".join(bad[:8]))
    return npf


def report_shadowed_rules(npf, csv_path):
    """字体加了新字形后，CSV 里针对这些码位的 repl 规则会失效（本体优先），逐条报出来。"""
    rules = npf_set_map.parse_csv(csv_path)
    dead = [fr for fr, _to, _ln in rules["repls"] if npf.gid_of(fr)]
    if not dead:
        return
    print(f"\n⚠ {len(dead)} 条 character_replacement 规则已被本体字形遮蔽（不再触发）：")
    for cp in dead:
        print(f"    U+{cp:04X} {chr(cp)}  现在由字体本身渲染 → 建议从 CSV 删除该行")


def load_icons(args, reserved, line_height, base_line):
    """读取并分配图标码位，返回 (mapping, glyphs{cp:glyph}, 报告行)。"""
    icons = npf_icons.scan_icons(args.icons_dir)
    if not icons:
        return {}, {}, ["图标：目录里没有 PNG"]
    names = [n for n, _p in icons]
    mapping, added, removed = npf_icons.assign(names, npf_icons.load_map(args.icon_map),
                                              args.icon_base, reserved)
    glyphs = {}
    skipped = []
    max_px = args.icon_max or line_height
    for name, path in icons:
        w, h = npf_icons.image_size(path)
        if max(w, h) > max_px:
            raise SystemExit(
                f"图标 {path} 是 {w}x{h}px，超过上限 {max_px}px（= 行高 {line_height}，"
                f"再大就会压到相邻行）。请把图缩到 ≤{max_px}px；确实要放宽用 --icon-max。")
        g = npf_icons.icon_glyph(path, args.icon_size, line_height, base_line,
                                 args.icon_align, args.icon_trim)
        if g is None:
            skipped.append(name)
            continue
        glyphs[mapping[name]] = g
    if skipped:
        for n in skipped:
            mapping.pop(n, None)
    info = [f"图标：{len(glyphs)} 个（尺寸跟随图片，上限 {max_px}px，2bpp）"]
    for name in sorted(mapping, key=lambda n: mapping[n]):
        g = glyphs.get(mapping[name])
        if g:
            info.append(f"    U+{mapping[name]:04X} {npf_icons.macro_name(name):16s} "
                        f"{g['w']}x{g['h']} adv={g['adv'] / 16:.1f}  ← {name}.png")
    if added:
        info.append("    新分配：" + ", ".join(f"{n}=U+{c:04X}" for n, c in added))
    if removed:
        info.append("    ⚠ 已删除但码位保留（避免引用串位）：" + ", ".join(removed))
    if skipped:
        info.append("    ⚠ 全透明已跳过：" + ", ".join(skipped))
    return mapping, glyphs, info


def main():
    t0 = time.time()
    ap = argparse.ArgumentParser(description="system.ttf + assets/icons → NPF1（含 GMP1 规则）")
    ap.add_argument("--out", default=r"spiffs\system.npf")
    ap.add_argument("--size", type=int, default=24, help="字号 px（默认 24）")
    ap.add_argument("--map", dest="map_csv", default=r"spiffs\font_replacement.csv",
                    help="GMP1 规则 CSV（默认 spiffs/font_replacement.csv；none 关闭）")
    ap.add_argument("--line-height", type=int, default=None, help="覆盖行高（默认按 hhea）")
    ap.add_argument("--base-line", type=int, default=None, help="覆盖基线（默认按 hhea）")
    ap.add_argument("--ul-pos", type=int, default=1, help="下划线位置（与现镜像一致）")
    ap.add_argument("--ul-thk", type=int, default=0, help="下划线粗细")
    ap.add_argument("--max-cmaps", type=int, default=MAX_CMAPS,
                    help="cmap 子表条数上限（默认 %d；每条运行期占 24B 内部 RAM）" % MAX_CMAPS)
    ap.add_argument("--sample", type=int, default=0,
                    help="均匀抽样 N 个码位（快速验证；不写图标/规则段/头文件）")
    ap.add_argument("--no-verify", action="store_true", help="跳过产出后的自检")
    # 图标
    ap.add_argument("--no-icons", action="store_true", help="不烘图标，也不动头文件/分配表")
    ap.add_argument("--icons-dir", default=ICONS_DIR)
    ap.add_argument("--icon-map", default=ICON_MAP)
    ap.add_argument("--icon-header", default=ICON_HEADER)
    ap.add_argument("--icon-size", type=int, default=0,
                    help="图标边长 px；0（默认）= 跟随图片自身尺寸，>0 则等比缩放到该尺寸")
    ap.add_argument("--icon-max", type=int, default=0,
                    help="图标尺寸上限 px（默认 0 = 行高）；超过直接报错，避免压到相邻行")
    ap.add_argument("--icon-align", choices=("center", "baseline"), default="center",
                    help="图标在行内的垂直对齐（默认 center）")
    ap.add_argument("--icon-trim", action="store_true",
                    help="先裁掉 PNG 透明边再缩放：让墨迹正好 icon-size（不裁则含 PNG 自带留白）")
    ap.add_argument("--icon-base", type=lambda s: int(s, 0), default=ICON_BASE_CP,
                    help="图标码位起点（默认 0xE000，PUA）")
    args = ap.parse_args()

    ttf = Ttf(BASE_TTF)
    line_height, base_line = ttf.vertical_metrics(args.size)
    if args.line_height is not None:
        line_height = args.line_height
    if args.base_line is not None:
        base_line = args.base_line
    print(f"源字体 {BASE_TTF}: {len(ttf.cmap)} 码位, upem {ttf.units_per_em}, "
          f"{args.size}px 行高 {line_height} 基线 {base_line}")

    base_cps = sorted(ttf.cmap)
    fonts = ImageFont.truetype(BASE_TTF, args.size)

    # 图标（--sample 只验证字体路径，不动图标资源）
    icon_map, icon_glyphs = {}, {}
    if args.no_icons or args.sample:
        icon_info = ["图标：已跳过" + ("（--no-icons）" if args.no_icons else "（--sample）")]
    else:
        icon_map, icon_glyphs, icon_info = load_icons(
            args, set(base_cps), line_height, base_line)
        for line in icon_info:
            print(line)

    base_set = set(base_cps)
    cps = base_cps + [cp for cp in icon_glyphs if cp not in base_set]
    cps = sorted(set(cps))
    if args.sample and args.sample < len(cps):
        step = len(cps) / args.sample
        cps = sorted({cps[int(i * step)] for i in range(args.sample)})
    print(f"待烘焙码位 {len(cps)}"
          + (f"（抽样 {args.sample}）" if args.sample else "")
          + (f"，其中图标 {len(icon_glyphs)}" if icon_glyphs else ""))

    glyphs, blanks = [], 0
    t1 = time.time()
    for n, cp in enumerate(cps):
        g = icon_glyphs.get(cp)
        if g is None:
            g = rasterize(fonts, chr(cp))
        if g is None:
            raise SystemExit(f"U+{cp:04X} 栅格化失败")
        blanks += 1 if g["w"] == 0 else 0
        glyphs.append(g)
        if (n + 1) % 5000 == 0:
            print(f"  栅格化 {n + 1}/{len(cps)}  {time.time() - t1:.1f}s")
    print(f"栅格化完成：{len(cps)} 个字形（空字形 {blanks}），{time.time() - t1:.1f}s")

    out = build_image(glyphs, cps, line_height, base_line, args.size,
                      args.ul_pos, args.ul_thk, 16, args.max_cmaps)
    with open(args.out, "wb") as f:
        f.write(out)
    npf = Npf(bytes(out))
    print(f"镜像写出：{args.out}  {len(out)} B")
    print(f"  glyph_dsc {npf.glyph_count * 16} B (gid0 占 1) | cmap {npf.cmap_num} 条 "
          f"{npf.cmap_num * 20} B | 位图 {npf.bitmap_size} B "
          f"| 行高 {npf.line_height} 基线 {npf.base_line}")

    if not args.no_verify:
        print(f"自检通过：{len(cps)} 个码位全部可查、位图无越界（{time.time() - t0:.1f}s）")

    # 图标分配表 + 头文件（只在真的刷进镜像时写；--sample 不动）
    if icon_map and not args.sample and not args.no_icons:
        npf_icons.save_map(args.icon_map, icon_map)
        npf_icons.emit_header(icon_map, args.icon_header, args.icons_dir,
                              args.icon_max or line_height)
        print(f"\n图标分配表：{args.icon_map}（{len(icon_map)} 条）")
        print(f"图标头文件：{args.icon_header}")

    map_csv = args.map_csv
    if args.sample:
        print("\n（--sample 模式：跳过 GMP1 规则段，避免规则目标缺失）")
        map_csv = None
    if map_csv and map_csv.lower() != "none":
        if not os.path.exists(map_csv):
            print(f"\n⚠ 规则 CSV 不存在，跳过规则段：{map_csv}")
        else:
            print()
            npf_set_map.apply_map(args.out, map_csv)
            final = Npf(open(args.out, "rb").read())
            report_shadowed_rules(final, map_csv)
    print(f"\n总耗时 {time.time() - t0:.1f}s")


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    main()
