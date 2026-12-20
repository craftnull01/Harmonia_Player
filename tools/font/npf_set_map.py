#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# SPDX-FileCopyrightText: 2026 ZYFDroid
# SPDX-License-Identifier: Unlicense
"""把 font_replacement.csv 编译成 NPF1 镜像末尾的 "GMP1" 替换规则段。

为什么是“追加段”而不是重新烘焙：
  重新生成 4.4MB 位图需要 tempdir/all24_bpp2.bin（或源 TTF）+ lv_font_conv；
  本工具直接在现有 system.npf 上追加/替换 GMP1 段，几秒完成，位图与 cmap 完全不动。

GMP1 段布局（全部小端，4B 对齐）：
  +0  "GMP1"                    magic
  +4  version u16 (=1)
  +6  flags   u16 (bit0=启用)
  +8  default_gid u16           (0xFFFF = 无)
  +10 zero_gid    u16           (0xFFFF = 无；零宽由执行器直接给空字形)
  +12 range_count u16           ← range_fallback 条数
  +14 repl_count  u16           ← character_replacement 条数
  +16 zero_count  u16           ← 零宽区间条数
  +18 reserved    u16
  +20 range_fallback[]          { lo u32 | hi u32 | gid u16 | pad u16 }  12B，按 lo 升序
  ... character_replacement[]   { from u32 | gid u16 | pad u16 }          8B，按 from 升序
  ... zero_range[]              { lo u32 | hi u32 }                       8B，按 lo 升序

header 指针（不动物体镜像的其它布局，老固件忽略即可）：
  +20 map_off u32 (0=无)
  +24 map_size u32
  +28 "GMP1"

用法：
  python tools/font/npf_set_map.py --npf spiffs/system.npf --csv spiffs/font_replacement.csv
  python tools/font/npf_set_map.py --npf spiffs/system.npf --csv ... --dry-run
"""
import argparse
import os
import struct
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from npf_verify import Npf  # noqa: E402

GMAP_MAGIC = b"GMP1"
HDR_MAP_OFF = 20
HDR_MAP_SIZE = 24
HDR_MAP_MAGIC = 28
SEG_HDR = 20
RANGE_REC = 12
REPL_REC = 8
ZERO_REC = 8
NO_GID = 0xFFFF


def parse_csv(path):
    """返回 rules = {"ranges": [(lo,hi,cp_to)], "repls": [(cp_from,cp_to)],
    "zeros": [(lo,hi)], "default": cp|None}。"""
    ranges, repls, zeros = [], [], []
    default = None
    with open(path, encoding="utf-8-sig") as f:
        for ln, raw in enumerate(f, 1):
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            cols = [c.strip() for c in line.split(",")]
            kind = cols[0].lower()
            try:
                if kind == "repl":
                    if len(cols) < 3:
                        raise ValueError("repl 需要 from,to")
                    repls.append((int(cols[1], 0), int(cols[2], 0), ln))
                elif kind == "range":
                    if len(cols) < 4:
                        raise ValueError("range 需要 lo,hi,to")
                    ranges.append((int(cols[1], 0), int(cols[2], 0), int(cols[3], 0), ln))
                elif kind == "zero":
                    if len(cols) < 3:
                        raise ValueError("zero 需要 lo,hi")
                    zeros.append((int(cols[1], 0), int(cols[2], 0), ln))
                elif kind == "default":
                    if len(cols) < 2:
                        raise ValueError("default 需要 to")
                    default = int(cols[1], 0)
                else:
                    raise ValueError(f"未知 kind: {kind}")
            except ValueError as e:
                raise SystemExit(f"{path}:{ln}: {e}  （原行：{raw.rstrip()}）")
    return {"ranges": ranges, "repls": repls, "zeros": zeros, "default": default}


def _check_no_overlap(items, what, path):
    """items: [(lo, hi, ...)]，按 lo 排序后检查区间不重叠。"""
    s = sorted(items, key=lambda x: x[0])
    for a, b in zip(s, s[1:]):
        if b[0] <= a[1]:
            raise SystemExit(
                f"{path}: {what} 区间重叠：U+{a[0]:04X}..U+{a[1]:04X} 与 "
                f"U+{b[0]:04X}..U+{b[1]:04X}")
    return s


def build_segment(npf, rules, csv_path="<rules>"):
    """把规则换算成 gid 并生成 GMP1 段；顺带做全部合法性校验。"""
    ranges = _check_no_overlap(rules["ranges"], "range_fallback", csv_path)
    zeros = _check_no_overlap(rules["zeros"], "zero", csv_path)
    repls = sorted(rules["repls"], key=lambda x: x[0])
    for a, b in zip(repls, repls[1:]):
        if a[0] == b[0]:
            raise SystemExit(f"{csv_path}: character_replacement 重复的 from=U+{a[0]:04X}")

    def to_gid(cp, what, ln):
        gid = npf.gid_of(cp)
        if gid == 0:
            raise SystemExit(
                f"{csv_path}:{ln}: {what} 的目标 U+{cp:04X} 在 NPF 里没有字形"
                f"（用 tools/font/gap_scan.py 找可用替身）")
        if gid >= NO_GID:
            raise SystemExit(f"{csv_path}:{ln}: 目标 gid={gid} 超出 u16 范围")
        return gid

    range_recs = [(lo, hi, to_gid(to, "range_fallback", ln)) for lo, hi, to, ln in ranges]
    repl_recs = [(fr, to_gid(to, "character_replacement", ln)) for fr, to, ln in repls]
    default_gid = NO_GID if rules["default"] is None else to_gid(rules["default"], "default", 0)

    seg = bytearray()
    seg += GMAP_MAGIC
    seg += struct.pack("<HHHHHHHH", 1, 1, default_gid, NO_GID,
                       len(range_recs), len(repl_recs), len(zeros), 0)
    for lo, hi, gid in range_recs:
        seg += struct.pack("<IIHH", lo, hi, gid, 0)
    for fr, gid in repl_recs:
        seg += struct.pack("<IHH", fr, gid, 0)
    for lo, hi, _ln in zeros:
        seg += struct.pack("<II", lo, hi)
    while len(seg) % 4:
        seg += b"\x00"
    return bytes(seg), range_recs, repl_recs, zeros, default_gid


def apply_map(npf_path, csv_path, out_path=None, dry_run=False):
    data = bytearray(open(npf_path, "rb").read())
    if data[:4] != b"NPF1":
        raise SystemExit(f"{npf_path}: 不是 NPF1 镜像")

    old_off = struct.unpack_from("<I", data, HDR_MAP_OFF)[0]
    old_size = struct.unpack_from("<I", data, HDR_MAP_SIZE)[0]
    base_len = len(data) - old_size if old_off and old_off + old_size <= len(data) else len(data)

    # 解析基础镜像（若已有 GMP1 段，先截断；total_size 只是本地校验用，临时改掉）
    base = bytearray(data[:base_len])
    struct.pack_into("<I", base, 16, base_len)
    npf = Npf(bytes(base))
    rules = parse_csv(csv_path)
    seg, range_recs, repl_recs, zeros, default_gid = build_segment(npf, rules, csv_path)

    out = bytearray(data[:base_len])
    if len(out) % 4:
        out += b"\x00" * (4 - len(out) % 4)
    map_off = len(out)
    out += seg
    struct.pack_into("<I", out, HDR_MAP_OFF, map_off)
    struct.pack_into("<I", out, HDR_MAP_SIZE, len(seg))
    out[HDR_MAP_MAGIC:HDR_MAP_MAGIC + 4] = GMAP_MAGIC
    struct.pack_into("<I", out, 16, len(out))                    # total_size
    struct.pack_into("<I", out, 12, zlib.crc32(bytes(out[64:])) & 0xFFFFFFFF)

    print(f"镜像            : {npf_path}  {len(data)} B"
          f"{'  (已有 GMP1 段，先截断)' if old_off else ''}")
    print(f"基础部分        : {base_len} B")
    print(f"GMP1 段         : {len(seg)} B @0x{map_off:X}")
    print(f"  range_fallback      : {len(range_recs)} 条")
    print(f"  character_replacement: {len(repl_recs)} 条")
    print(f"  zero_range          : {len(zeros)} 条")
    print(f"  default_gid         : "
          f"{'0xFFFF(无)' if default_gid == NO_GID else f'gid {default_gid}'}")
    print(f"新镜像          : {len(out)} B（+{len(out) - len(data)} B）")
    if dry_run:
        print("--dry-run：未写文件")
        return
    dst = out_path or npf_path
    tmp = dst + ".tmp"
    open(tmp, "wb").write(out)
    os.replace(tmp, dst)
    print(f"已写入          : {dst}")


def main():
    ap = argparse.ArgumentParser(description="把替换规则编译进 NPF1 镜像（GMP1 段）")
    ap.add_argument("--npf", default=r"spiffs\system.npf")
    ap.add_argument("--csv", default=r"spiffs\font_replacement.csv")
    ap.add_argument("--out", default=None, help="输出路径（默认原地替换）")
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()
    apply_map(args.npf, args.csv, args.out, args.dry_run)


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    main()
