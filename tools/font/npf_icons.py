#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# SPDX-FileCopyrightText: 2026 ZYFDroid
# SPDX-License-Identifier: Unlicense
"""把 `assets/icons/*.png` 变成 NPF 里的字形，并生成"图片名 → 码位"的 C 头文件。

为什么用图片而不是往字库里塞 emoji：位图字库是 2bpp 灰度，图片（白色 + alpha）本来
就是为目标尺寸画的，烘进去比找一套单色符号字体可控得多，也不用处理字体许可。

约定：
  · 图片用 **alpha 通道**当墨迹（RGB 只用来画预览，白色/黑色都行）；
  · 等比缩放到 `size` 像素见方（默认 24，与 24px 系统字体同高）；
  · 码位落在 PUA **U+E000 起**（NPF 基础字库与 montserrat 的 `LV_SYMBOL_*` 都不占这段，
    所以不会互相遮挡）；分配结果记录在 `assets/icons/icons.csv`，删图标不回收码位；
  · 生成的头文件里每个图标一个字符串宏，直接塞给 `lv_label_set_text()`。
"""
import os

try:
    from PIL import Image
except ImportError:  # pragma: no cover
    raise SystemExit("需要 Pillow：pip install pillow")

# 8bit → 2bit 量化（四舍五入到 0..3），与 npf_build 的字体量化一致
QUANT = bytes((v * 3 + 127) // 255 for v in range(256))


def scan_icons(icon_dir):
    """返回 [(name, path)]，name 是去掉扩展名的文件名，按名字排序（分配码位稳定）。"""
    if not os.path.isdir(icon_dir):
        return []
    out = []
    for fn in sorted(os.listdir(icon_dir), key=str.lower):
        if fn.lower().endswith((".png", ".webp", ".bmp")):
            out.append((os.path.splitext(fn)[0], os.path.join(icon_dir, fn)))
    return out


def load_map(map_path):
    """读 `icons.csv`（name,cp），返回 {name: cp}。文件不存在返回 {}。"""
    m = {}
    if not os.path.exists(map_path):
        return m
    with open(map_path, encoding="utf-8-sig") as f:
        for raw in f:
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            cols = [c.strip() for c in line.split(",")]
            if len(cols) < 2:
                continue
            try:
                m[cols[0]] = int(cols[1], 0)
            except ValueError:
                continue
    return m


def save_map(map_path, mapping):
    lines = ["# name,cp —— 由 tools/font/npf_build.py 自动维护",
             "# 码位固定在 U+E000 起的 PUA；删掉的图标不会回收码位（避免已有引用串位）。"]
    for name in sorted(mapping):
        lines.append(f"{name},0x{mapping[name]:04X}")
    os.makedirs(os.path.dirname(map_path) or ".", exist_ok=True)
    with open(map_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + "\n")


def assign(names, mapping, base_cp, reserved):
    """给新图标分配码位：沿用 mapping 里已有的，新图标从 base_cp 往后找空位。

    返回 (新 mapping, 新增列表, 已删除列表)。reserved 是基础字库已有的码位集合。
    """
    keep = {}
    used = set()
    for name, cp in mapping.items():
        if name in names:
            keep[name] = cp
            used.add(cp)
    removed = sorted(set(mapping) - set(names))
    added = []
    nxt = base_cp
    for name in sorted(names):
        if name in keep:
            continue
        while nxt in used or nxt in reserved:
            nxt += 1
        keep[name] = nxt
        used.add(nxt)
        added.append((name, nxt))
        nxt += 1
    return keep, added, removed


def image_size(path):
    """PNG 原始尺寸 (w, h)。"""
    with Image.open(path) as im:
        return im.size


def icon_glyph(path, size, line_height, base_line, align="center", trim=False):
    """图片 → LVGL 字形（adv 为 1/16 px，ofs_y 为"位图底边相对基线"）。

    `size=0` 表示**跟随图片自身尺寸**（1:1 不缩放，边缘最干净）；>0 时等比缩放到
    `size` 见方。取 alpha 当墨迹、2bpp 量化后按墨迹紧裁剪；adv 用（缩放后的）
    **名义宽度**，保留图片自带的左右留白，图标之间间距才一致。
    `trim=True` 时先裁掉 PNG 的透明边再缩放，让**墨迹本身**正好是 size 见方。
    """
    im = Image.open(path).convert("RGBA")
    if trim:
        ink0 = im.getchannel("A").point(QUANT).getbbox()
        if ink0 is None:
            return None                               # 全透明：跳过
        im = im.crop(ink0)
    if not size:
        size = max(im.size)
    w0, h0 = im.size
    scale = size / max(w0, h0)
    sw, sh = max(1, round(w0 * scale)), max(1, round(h0 * scale))
    if (sw, sh) != (w0, h0):
        im = im.resize((sw, sh), Image.LANCZOS)

    alpha = im.getchannel("A").point(QUANT)          # 0..3
    box = alpha.getbbox()
    if box is None:
        return None                                   # 全透明：跳过
    x0, y0, x1, y1 = box
    bw, bh = x1 - x0, y1 - y0
    px = alpha.crop(box).tobytes()

    # 名义方框（缩放后整张图）在行内的垂直位置
    if align == "baseline":
        bottom_above = 0                              # 底边贴基线
    else:                                             # center：整行垂直居中
        center_above = (line_height - 2 * base_line) // 2
        bottom_above = center_above - (sh + 1) // 2
    bottom_above += sh - y1                           # 名义底边 → 墨迹底边
    return {
        "adv": sw * 16,
        "w": bw,
        "h": bh,
        "ox": x0,
        "oy": bottom_above,
        "px": px,
    }


def macro_name(name):
    """`ic_more` → `ICON_MORE`；非法字符变下划线，数字开头补前缀。"""
    base = name[3:] if name.lower().startswith("ic_") else name
    out = "".join(c.upper() if (c.isalnum() or c == "_") else "_" for c in base)
    while "__" in out:
        out = out.replace("__", "_")
    out = out.strip("_")
    if not out or out[0].isdigit():
        out = "ICON_" + out
    return "ICON_" + out if not out.startswith("ICON_") else out


def emit_header(mapping, out_path, icon_dir, max_px):
    """生成 `图片名 → UTF-8 字符串宏` 的头文件（含来源/码位注释）。"""
    guard = "FONT_ICONS_H"
    lines = [
        "/*******************************************************************************",
        " * font_icons.h —— 图标字体宏（**自动生成，不要手改**）",
        " *",
        " * 源文件：assets/icons 目录里的 PNG（白色 + alpha），由 tools/font/npf_build.py 烘进",
        " * `spiffs/system.npf` 的 PUA 段；码位记录在 assets/icons/icons.csv。",
        " *",
        f" * 重新生成：python tools/font/npf_build.py         （图标尺寸跟随 PNG，2bpp，上限 {max_px}px）",
        " * 注意事项：",
        " *   · 图标只存在于 NPF 全字库，**必须用 UI_SYSTEM_FONT（24px）**的 label 才显示；",
        " *   · font 镜像和本头文件要一起更新，否则图标位置会错位（宏里是真实码位）；",
        " *   · 用法：lv_label_set_text(label, ICON_MORE \" 设置\");",
        " ******************************************************************************/",
        "#ifndef " + guard,
        "#define " + guard,
        "",
    ]
    for name in sorted(mapping, key=lambda n: mapping[n]):
        cp = mapping[name]
        utf8 = chr(cp).encode("utf-8")
        lit = "".join("\\x%02X" % b for b in utf8)
        lines.append(f"/* U+{cp:04X}  {name}.png */")
        lines.append(f'#define {macro_name(name)} "{lit}"')
        lines.append("")
    lines += ["#endif /* " + guard + " */", ""]
    os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)
    with open(out_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))


if __name__ == "__main__":
    import sys

    imgs = scan_icons(sys.argv[1] if len(sys.argv) > 1 else "assets/icons")
    for name, path in imgs:
        g = icon_glyph(path, 24, 32, 7)
        print(f"{name}: {Image.open(path).size} → {g['w']}x{g['h']} "
              f"adv={g['adv'] / 16:.1f} ofs=({g['ox']},{g['oy']}) {len(g['px'])}B")
