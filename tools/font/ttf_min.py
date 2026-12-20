#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# SPDX-FileCopyrightText: 2026 ZYFDroid
# SPDX-License-Identifier: Unlicense
"""极小 TTF 解析：只取打包字体需要的表（cmap / head / hhea / OS-2 / maxp / post）。

**不依赖 fontTools**。`npf_build.py` 用它枚举码位与量行高/基线；真机字形栅格化交给
Pillow（内部就是 FreeType，与 lv_font_conv 同一套引擎）。

参考：OpenType 规范里 head/hhea/OS-2/maxp/post 的字段偏移。
"""
import struct


class Ttf:
    def __init__(self, path):
        self.path = path
        self.data = open(path, "rb").read()
        d = self.data
        if d[:4] == b"ttcf":
            raise SystemExit(f"{path}: 是 TTC 集合，请先拆出单个 face")
        if d[:4] not in (b"\x00\x01\x00\x00", b"true", b"OTTO"):
            raise SystemExit(f"{path}: 不是 TrueType/OpenType（magic={d[:4]!r}）")

        num_tables = struct.unpack_from(">H", d, 4)[0]
        self.tables = {}
        for i in range(num_tables):
            tag, _chk, off, ln = struct.unpack_from(">4sIII", d, 12 + i * 16)
            self.tables[tag.decode("latin-1")] = (off, ln)

        head = self._tab("head")
        self.units_per_em = struct.unpack_from(">H", d, head + 18)[0]
        self.index_to_loc = struct.unpack_from(">h", d, head + 50)[0]

        hhea = self._tab("hhea")
        self.hhea_ascent, self.hhea_descent, self.hhea_line_gap = \
            struct.unpack_from(">hhh", d, hhea + 4)
        self.num_glyphs = struct.unpack_from(">H", d, self._tab("maxp") + 4)[0]

        self.os2 = None
        if "OS/2" in self.tables:
            o = self._tab("OS/2")
            self.os2 = {
                "version": struct.unpack_from(">H", d, o)[0],
                "typo_ascent": struct.unpack_from(">h", d, o + 68)[0],
                "typo_descent": struct.unpack_from(">h", d, o + 70)[0],
                "typo_line_gap": struct.unpack_from(">h", d, o + 72)[0],
                "win_ascent": struct.unpack_from(">H", d, o + 74)[0],
                "win_descent": struct.unpack_from(">H", d, o + 76)[0],
            }

        # post 表：下划线位置/粗细（LVGL 的 ul_pos/ul_thk 用得到，取不到就用默认）
        self.post_ul_pos = self.post_ul_thk = None
        if "post" in self.tables:
            p = self._tab("post")
            ul_pos, ul_thk = struct.unpack_from(">hh", d, p + 8)
            self.post_ul_pos, self.post_ul_thk = ul_pos, ul_thk

        self.cmap, self.cmap_format = self._parse_cmap()

    def _tab(self, name):
        if name not in self.tables:
            raise SystemExit(f"{self.path}: 缺少 {name} 表")
        return self.tables[name][0]

    # ── cmap ────────────────────────────────────────────────────────────────
    def _parse_cmap(self):
        d = self.data
        base = self._tab("cmap")
        n = struct.unpack_from(">H", d, base + 2)[0]
        best = None
        for i in range(n):
            pid, eid, off = struct.unpack_from(">HHI", d, base + 4 + i * 8)
            fmt = struct.unpack_from(">H", d, base + off)[0]
            score = {(3, 10): 5, (0, 4): 4, (3, 1): 3, (0, 3): 2, (0, 6): 1}.get((pid, eid), 0)
            if fmt in (4, 12) and (best is None or score > best[0]):
                best = (score, fmt, base + off)
        if best is None:
            raise SystemExit(f"{self.path}: 没有可用 cmap 子表（需要 format 4/12）")
        _score, fmt, off = best
        return (self._cmap4(off) if fmt == 4 else self._cmap12(off)), fmt

    def _cmap4(self, off):
        d = self.data
        seg_x2 = struct.unpack_from(">H", d, off + 6)[0]
        seg = seg_x2 // 2
        ends = struct.unpack_from(">" + "H" * seg, d, off + 14)
        starts = struct.unpack_from(">" + "H" * seg, d, off + 16 + seg_x2)
        deltas = struct.unpack_from(">" + "h" * seg, d, off + 16 + seg_x2 * 2)
        ro_base = off + 16 + seg_x2 * 3
        ros = struct.unpack_from(">" + "H" * seg, d, ro_base)
        m = {}
        for i in range(seg):
            for cp in range(starts[i], min(ends[i], 0xFFFE) + 1):
                if ros[i] == 0:
                    gid = (cp + deltas[i]) & 0xFFFF
                else:
                    p = ro_base + i * 2 + ros[i] + (cp - starts[i]) * 2
                    if p + 2 > len(d):
                        continue
                    gid = struct.unpack_from(">H", d, p)[0]
                    if gid:
                        gid = (gid + deltas[i]) & 0xFFFF
                if gid:
                    m[cp] = gid
        return m

    def _cmap12(self, off):
        d = self.data
        n = struct.unpack_from(">I", d, off + 12)[0]
        m = {}
        for i in range(n):
            s, e, g = struct.unpack_from(">III", d, off + 16 + i * 12)
            for cp in range(s, e + 1):
                m[cp] = g + (cp - s)
        return m

    # ── 行高 / 基线（与 lv_font_conv 的取整口径一致）─────────────────────────
    def vertical_metrics(self, size_px):
        """返回 (line_height, base_line)，单位 px。

        口径（用现镜像 32/7 反推验证过）：
          ascent  = floor(hhea.ascender * size / upem)
          descent = ceil(-hhea.descender * size / upem)
          line_height = ascent + descent，base_line = descent
        """
        upem = self.units_per_em
        ascent = (self.hhea_ascent * size_px) // upem
        descent = -((self.hhea_descent * size_px) // upem)   # 向负无穷取整后再取正
        if descent < 0:
            descent = 0
        return ascent + descent, descent


def contiguous_runs(cps):
    """升序码位 → 连续段 [(lo, count)]。"""
    runs = []
    for cp in cps:
        if runs and cp == runs[-1][0] + runs[-1][1]:
            runs[-1][1] += 1
        else:
            runs.append([cp, 1])
    return [(lo, n) for lo, n in runs]


if __name__ == "__main__":
    import sys

    t = Ttf(sys.argv[1] if len(sys.argv) > 1 else "assets/font/system.ttf")
    cps = sorted(t.cmap)
    runs = contiguous_runs(cps)
    lh, bl = t.vertical_metrics(24)
    print(f"{t.path}")
    print(f"  upem {t.units_per_em}  glyphs {t.num_glyphs}  cmap format {t.cmap_format}")
    print(f"  hhea asc/desc/gap {t.hhea_ascent}/{t.hhea_descent}/{t.hhea_line_gap}"
          f"  → 24px line_height {lh} base_line {bl}")
    print(f"  post 下划线 pos/thk {t.post_ul_pos}/{t.post_ul_thk}")
    print(f"  码位 {len(cps)}  连续段 {len(runs)}")
