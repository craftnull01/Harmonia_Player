#!/usr/bin/env python3
"""把用户提供的录音机参考图转成 LVGL 橙色 ARGB8888 图标。

参考图是透明底的黑色线稿（圆角机身 + 两个并排圆环）。飞地列表的
其余图标都使用暖纸主题的强调橙色，因此这里只取参考图的 alpha，
裁掉透明留白后缩放并染成橙色；最终显示为 38×34 像素。
"""

from __future__ import annotations

import argparse
from pathlib import Path

from PIL import Image


WIDTH = 38
HEIGHT = 34
ACCENT = (247, 77, 25)  # harmonia_theme_color(3)，与飞地其他图标一致
REFERENCE = Path(__file__).with_name("recorder_icon_reference.png")


def make_icon() -> Image.Image:
    """从参考 alpha 生成直通（非预乘）ARGB8888 图标。"""
    with Image.open(REFERENCE) as source:
        alpha = source.convert("RGBA").getchannel("A")
    bbox = alpha.getbbox()
    if bbox is None:
        raise ValueError("录音机参考图没有可见内容")
    mask = alpha.crop(bbox).resize((WIDTH, HEIGHT), Image.Resampling.LANCZOS)
    rgba = Image.new("RGBA", (WIDTH, HEIGHT), ACCENT + (0,))
    rgba.putalpha(mask)
    return rgba


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--out", default="main/ui/recorder_icon.c")
    parser.add_argument("--preview", default="build/recorder_icon_preview.png")
    args = parser.parse_args()

    rgba = make_icon()
    out = Path(args.out)
    data = rgba.tobytes("raw", "BGRA")  # LVGL ARGB8888：蓝、绿、红、alpha
    out.write_text("\n".join([
        "/* 由 tools/make_recorder_icon.py 生成，勿手改。 */",
        '#include "lvgl.h"',
        '#include "ui/recorder_icon.h"',
        "",
        "/* 38×34 录音机线稿，参考图 alpha 染色；橙色与 harmonia_theme_color(3) 一致。 */",
        "static const uint8_t recorder_icon_pixels[] = {",
    ]) + "\n" + "\n".join(
        "    " + ",".join(f"0x{b:02X}" for b in data[i:i + 16]) + ","
        for i in range(0, len(data), 16)
    ) + "\n" + "\n".join([
        "};",
        "",
        "const lv_image_dsc_t recorder_icon = {",
        "    .header = {",
        "        .magic = LV_IMAGE_HEADER_MAGIC,",
        "        .cf = LV_COLOR_FORMAT_ARGB8888,",
        "        .flags = 0,",
        f"        .w = {WIDTH},",
        f"        .h = {HEIGHT},",
        f"        .stride = {WIDTH * 4},",
        "        .reserved_2 = 0,",
        "    },",
        f"    .data_size = {WIDTH * HEIGHT * 4},",
        "    .data = recorder_icon_pixels,",
        "    .reserved = NULL,",
        "    .reserved_2 = NULL,",
        "};",
        "",
    ]), encoding="utf-8")

    # 透明图标按实际底板色预览，放大用最近邻方便检查抗锯齿边缘。
    prev = Path(args.preview)
    prev.parent.mkdir(parents=True, exist_ok=True)
    bg = Image.new("RGBA", (WIDTH, HEIGHT), (239, 235, 230, 255))
    preview = Image.alpha_composite(bg, rgba)
    preview.resize((WIDTH * 10, HEIGHT * 10), Image.Resampling.NEAREST).save(prev)


if __name__ == "__main__":
    main()
