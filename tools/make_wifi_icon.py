#!/usr/bin/env python3
"""把用户提供的 Wi‑Fi 参考图转成 LVGL 橙色 ARGB8888 图标。

参考图为白底深色线稿。先按亮度取出抗锯齿覆盖率，裁掉留白后缩放到
38×30，再染成与飞地其余入口一致的强调橙色。
"""

from __future__ import annotations

import argparse
from pathlib import Path

from PIL import Image, ImageOps


WIDTH = 38
HEIGHT = 30
ACCENT = (240, 78, 31)  # 暖纸主题橙
REFERENCE = Path(__file__).with_name("wifi_icon_reference.png")


def make_icon() -> Image.Image:
    with Image.open(REFERENCE) as source:
        gray = source.convert("L")
    bbox = gray.point(lambda p: 255 if p < 245 else 0).getbbox()
    if bbox is None:
        raise ValueError("Wi-Fi 参考图没有可见内容")
    ink = ImageOps.invert(gray.crop(bbox))
    hi = ink.getextrema()[1]
    if hi == 0:
        raise ValueError("Wi-Fi 参考图为空白")
    ink = ink.point(lambda p: p * 255 // hi)
    mask = ink.resize((WIDTH, HEIGHT), Image.Resampling.LANCZOS)
    rgba = Image.new("RGBA", (WIDTH, HEIGHT), ACCENT + (0,))
    rgba.putalpha(mask)
    return rgba


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--out", default="main/ui/wifi_icon.c")
    parser.add_argument("--preview", default="build/wifi_icon_preview.png")
    args = parser.parse_args()

    rgba = make_icon()
    out = Path(args.out)
    data = rgba.tobytes("raw", "BGRA")  # LVGL ARGB8888：蓝、绿、红、alpha
    out.write_text("\n".join([
        "/* 由 tools/make_wifi_icon.py 生成，勿手改。 */",
        '#include "lvgl.h"',
        '#include "ui/wifi_icon.h"',
        "",
        "/* 38×30 Wi-Fi 线稿，参考图亮度覆盖率染色；橙色与主题一致。 */",
        "static const uint8_t wifi_icon_pixels[] = {",
    ]) + "\n" + "\n".join(
        "    " + ",".join(f"0x{b:02X}" for b in data[i:i + 16]) + ","
        for i in range(0, len(data), 16)
    ) + "\n" + "\n".join([
        "};",
        "",
        "const lv_image_dsc_t wifi_icon = {",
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
        "    .data = wifi_icon_pixels,",
        "    .reserved = NULL,",
        "    .reserved_2 = NULL,",
        "};",
        "",
    ]), encoding="utf-8")

    prev = Path(args.preview)
    prev.parent.mkdir(parents=True, exist_ok=True)
    bg = Image.new("RGBA", (WIDTH, HEIGHT), (237, 235, 231, 255))
    preview = Image.alpha_composite(bg, rgba)
    preview.resize((WIDTH * 10, HEIGHT * 10), Image.Resampling.NEAREST).save(prev)


if __name__ == "__main__":
    main()
