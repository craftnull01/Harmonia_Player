#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# SPDX-FileCopyrightText: 2026 ZYFDroid
# SPDX-License-Identifier: Unlicense
"""扫描曲库的“实际显示文本”，统计 NPF 全字库的缺字情况。

显示文本来源（与固件界面一致）：
  · 目录名、曲目文件名（去扩展名）；
  · 根目录与子目录里的 .pl 歌单文件名；
  · .ecov/<相对路径>.npd 的 title / subtitle（界面优先显示它们，见 song_meta.h）。

判定（按 LVGL 9.4 的 get_glyph_dsc_id 语义）：
  · 缺字：cmap 里查不到（gid=0）→ 目前画 1px 细方框；
  · 空白字形：gid 存在但位图 0×0（例如旧镜像是 8.4 语义时可能出现的错位），
    单独列出供排查；
  · 空格/控制/格式字符不算缺字。

输出：
  · 报告 txt（逐码位、频次、示例、建议替代）；
  · 可直接粘进 font_replacement.csv 的规则行（--csv）。

用法：
  python tools/font/gap_scan.py --root Q:\\MP3Player --npf spiffs/system.npf
"""
import argparse
import os
import struct
import sys
import unicodedata
from collections import Counter, defaultdict

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from npf_verify import Npf  # noqa: E402

# 内置的“建议替代”规则，必须与固件实际使用的 font_replacement.csv 保持一致；
# 这里只用于报告可读性，不参与判定。
SPECIAL = {
    0x301C: 0xFF5E,  # 〜 WAVE DASH → ～ FULLWIDTH TILDE（同形，NPF 有）
    0x266B: 0x266C,  # ♫ → ♬
    0x266A: 0x266A,  # ♪（有，仅作参考）
    0x2B50: 0x2605,  # ⭐ → ★
    0x2B55: 0x25CB,  # ⭕ → ○
    0x2011: 0x2010,  # ‑ NON-BREAKING HYPHEN → ‐ HYPHEN
    0x2044: 0x002F,  # ⁄ FRACTION SLASH → /
    0x2212: 0x002D,  # − MINUS SIGN → -
    0x00A0: 0x0020,  # 不可见空格（NPF 有，正常不会进来）
}


def is_blank_char(cp):
    cat = unicodedata.category(chr(cp))
    return cat[0] in "CZ" or chr(cp).isspace()


def is_zero_width(cp):
    """组合附加符 / 变体选择符 / 零宽格式字符：应映射成“零宽字形”。"""
    cat = unicodedata.category(chr(cp))
    return (cat in ("Mn", "Me", "Cf")
            or 0xFE00 <= cp <= 0xFE0F
            or 0xE0100 <= cp <= 0xE01EF
            or 0x1F3FB <= cp <= 0x1F3FF)


def suggest(cp):
    """给出建议替代码位；0 表示“零宽”；None 表示“交给区间规则”。"""
    if cp in SPECIAL:
        return SPECIAL[cp]
    if is_zero_width(cp):
        return 0
    if 0x0080 <= cp <= 0x024F or 0x0370 <= cp <= 0x04FF or 0x1E00 <= cp <= 0x1EFF:
        return 0x25A1
    if (0x2E80 <= cp <= 0x9FFF or 0x3400 <= cp <= 0x4DBF or 0xAC00 <= cp <= 0xD7AF
            or 0xF900 <= cp <= 0xFAFF or 0x20000 <= cp <= 0x3FFFF):
        return 0x56D7
    if 0x1F000 <= cp <= 0x1FAFF:
        return 0x56D7
    if 0x2600 <= cp <= 0x27BF:
        return 0x203B
    return None


def read_npd(path):
    """只读 .npd 头部的 title/subtitle，跳过封面（song_meta.h 的格式）。"""
    try:
        with open(path, "rb") as f:
            h = f.read(4)
            if len(h) < 4:
                return None
            n = struct.unpack("<i", h)[0]
            if n <= 0 or n > 4096:
                return None
            title = f.read(n)
            h = f.read(4)
            if len(h) < 4:
                return title.decode("utf-8", "replace"), ""
            m = struct.unpack("<i", h)[0]
            if m < 0 or m > 4096:
                return title.decode("utf-8", "replace"), ""
            sub = f.read(m) if m else b""
            return title.decode("utf-8", "replace"), sub.decode("utf-8", "replace")
    except OSError:
        return None


def collect(root):
    """返回 [(kind, 相对路径, 显示文本)]。"""
    out = []
    for f in os.listdir(root):
        p = os.path.join(root, f)
        if os.path.isfile(p) and f.lower().endswith(".pl"):
            out.append(("playlist", f, f))
    for top_name in ("musics", "playlists"):
        top = os.path.join(root, top_name)
        if not os.path.isdir(top):
            continue
        for dp, dns, fns in os.walk(top):
            dns[:] = [d for d in dns if not d.startswith(".")]
            for d in dns:
                full = os.path.join(dp, d)
                out.append(("dir", os.path.relpath(full, root), d))
            for f in fns:
                low = f.lower()
                if low.endswith((".mp3", ".flac", ".ogg", ".wav", ".pl")):
                    base = os.path.splitext(f)[0]
                    kind = "playlist" if low.endswith(".pl") else "file"
                    out.append((kind, os.path.relpath(os.path.join(dp, f), root), base))
    # .ecov 里的 .npd（界面真正显示的标题/艺术家）
    ecov = os.path.join(root, ".ecov")
    if os.path.isdir(ecov):
        for dp, _dns, fns in os.walk(ecov):
            for f in fns:
                if not f.lower().endswith(".npd"):
                    continue
                r = read_npd(os.path.join(dp, f))
                if not r:
                    continue
                title, sub = r
                rel = os.path.relpath(os.path.join(dp, f), ecov)
                if title:
                    out.append(("npd-title", rel, title))
                if sub:
                    out.append(("npd-sub", rel, sub))
    return out


def main():
    ap = argparse.ArgumentParser(description="统计曲库相对 NPF 字库的缺字")
    ap.add_argument("--root", required=True, help="曲库根目录（如 Q:\\MP3Player）")
    ap.add_argument("--npf", default=r"spiffs\system.npf")
    ap.add_argument("--out", default=r"tempdir\gap_report.txt")
    ap.add_argument("--csv", default=None, help="输出建议规则 CSV")
    ap.add_argument("--top", type=int, default=40)
    args = ap.parse_args()

    npf = Npf(open(args.npf, "rb").read())
    names = collect(args.root)

    # 9.4 语义下的精确覆盖集合（用于区分“缺字”与“错字”）
    exact = set()
    for c in npf.cmaps:
        if c["type"] == 2:      # FORMAT0_TINY：整段连续有字形
            exact.update(range(c["start"], c["start"] + c["len"]))
        elif c["type"] == 0:    # FORMAT0_FULL：ofs==0 且非段首 = 该码位无字形
            for i, off in enumerate(c["ofs"]):
                if off != 0 or c["start"] + i == c["start"]:
                    exact.add(c["start"] + i)
        else:                   # SPARSE：unicode_list 里列出的才有
            exact.update(c["start"] + v for v in c["uni"])

    # montserrat 兜底字体能显示的码位（它们实际不会缺，报告里标注即可）
    mont = set()
    try:
        import re
        mc = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..",
                          "managed_components", "lvgl__lvgl", "src", "font", "lv_font_montserrat_24.c")
        s = open(mc, encoding="utf-8", errors="replace").read()
        m = re.search(r"static const uint16_t unicode_list_1\[\] = \{(.*?)\};", s, re.S)
        vals = [int(x, 16) for x in re.findall(r"0x([0-9a-fA-F]+)", m.group(1))]
        mont = set(range(0x20, 0x7F)) | {176 + v for v in vals}
    except Exception:
        pass

    counter = Counter()
    field = defaultdict(Counter)
    examples = defaultdict(list)
    blank = Counter()
    affected = set()

    for kind, rel, text in names:
        cps = {ord(ch) for ch in text}
        for cp in cps:
            if cp in exact and npf.bitmap_len(npf.gid_of(cp)) == 0 and not is_blank_char(cp):
                blank[cp] += 1
            if npf.gid_of(cp) == 0 and not is_blank_char(cp):
                counter[cp] += 1
                field[cp][kind] += 1
                affected.add(rel)
                if len(examples[cp]) < 3:
                    examples[cp].append(f"{rel} [{kind}]")

    uniq_chars = {ord(ch) for _k, _r, t in names for ch in t}
    lines = []
    lines.append(f"曲库: {args.root}")
    lines.append(f"显示名: {len(names)} 条；唯一字符 {len(uniq_chars)} 个")
    lines.append(f"缺字: {len(counter)} 种码位，影响 {len(affected)} 个名字")
    lines.append(f"空白字形(gid 有但位图 0×0): {len(blank)} 种")
    lines.append("")

    lines.append("=" * 78)
    lines.append("按频次：缺字码位")
    lines.append("=" * 78)
    for cp, n in counter.most_common(args.top):
        try:
            name = unicodedata.name(chr(cp))
        except ValueError:
            name = "<unassigned>"
        sug = suggest(cp)
        sug_txt = "零宽" if sug == 0 else (f"U+{sug:04X}" if sug else "（区间默认）")
        mt = "  [montserrat 有→实际不缺]" if cp in mont else ""
        lines.append(f"\nU+{cp:04X}  {name}  文件数={n}  建议={sug_txt}{mt}")
        lines.append(f"  来源: " + ", ".join(f"{k}×{v}" for k, v in field[cp].most_common()))
        for ex in examples[cp]:
            lines.append(f"  例: {ex}")

    if blank:
        lines.append("")
        lines.append("=" * 78)
        lines.append("空白字形（可能要在镜像里重映射）")
        lines.append("=" * 78)
        for cp, n in blank.most_common(20):
            lines.append(f"U+{cp:04X}  文件数={n}  gid={npf.gid_of(cp)}")

    lines.append("")
    lines.append("=" * 78)
    lines.append("建议规则（可直接粘入 font_replacement.csv）")
    lines.append("=" * 78)
    for cp, n in counter.most_common():
        sug = suggest(cp)
        if sug == 0:
            lines.append(f"zero,0x{cp:04X},0x{cp:04X}")
        elif sug:
            lines.append(f"repl,0x{cp:04X},0x{sug:04X}")

    text = "\n".join(lines) + "\n"
    os.makedirs(os.path.dirname(args.out) or ".", exist_ok=True)
    with open(args.out, "w", encoding="utf-8") as f:
        f.write(text)
    print(text)
    print(f"报告已写入: {args.out}")

    if args.csv:
        with open(args.csv, "w", encoding="utf-8") as f:
            f.write("# kind,from,to,note  （由 gap_scan.py 生成，人工复核后转正）\n")
            for cp, _n in counter.most_common():
                sug = suggest(cp)
                if sug == 0:
                    f.write(f"zero,0x{cp:04X},0x{cp:04X},组合/零宽\n")
                elif sug:
                    f.write(f"repl,0x{cp:04X},0x{sug:04X},\n")
        print(f"CSV 已写入: {args.csv}")


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    main()
