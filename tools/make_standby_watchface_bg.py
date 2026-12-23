"""生成黑胶唱机待机表盘的 460×460 无字底图。

只保留纸张、黑胶盘、两圈细弦和细小刻度。小时主刻度与三枚橙色
指示点由 watchface.c 根据 RTC 动态绘制，因此这里不烘焙进底图。
"""
from pathlib import Path
import math

import numpy as np
from PIL import Image, ImageDraw


ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "build" / "watchface_standby"
SIZE = 460
SS = 4  # 四倍超采样，缩小后圆环与斜向刻度有平滑边缘
CX = CY = SIZE // 2

# 与 watchface.c 的底图配色保持一致：暖纸、微暖墨盘、橙色指示。
PAPER = (232, 230, 226)
DISC = (19, 18, 17)
RING = (178, 173, 164)
MINOR_TICK = (112, 107, 99)

# 黑盘放大到旧版第一圈圆环的半径（124px）；原有外圈改成秒环，
# 再新增分环与更外一层的小刻度，保持同心仪表的视觉节奏。
DISC_R = 124.0
SECOND_R = 151.0
MINUTE_R = 177.0
MAJOR_INNER_R = 190.0
MAJOR_OUTER_R = 214.0
MINOR_INNER_R = 201.0
MINOR_OUTER_R = 208.0


def xy(radius: float, angle: float) -> tuple[int, int]:
    """极坐标（12 点方向为 0°，顺时针）转四倍超采样画布坐标。"""
    rad = math.radians(angle)
    x = (CX + math.sin(rad) * radius) * SS
    y = (CY - math.cos(rad) * radius) * SS
    return (round(x), round(y))


hi = Image.new("RGB", (SIZE * SS, SIZE * SS), PAPER)
draw = ImageDraw.Draw(hi)


def ring(radius: float, width: float, color: tuple[int, int, int]) -> None:
    box = [
        round((CX - radius) * SS),
        round((CY - radius) * SS),
        round((CX + radius) * SS),
        round((CY + radius) * SS),
    ]
    draw.ellipse(box, outline=color, width=round(width * SS))


# 两圈细线：内圈走秒点，外圈走稍大的分点。
ring(SECOND_R, 1.15, RING)
ring(MINUTE_R, 1.15, RING)

# 48 枚小型分钟纹（整点位置留给动态绘制的小时主刻度）。
for idx in range(60):
    if idx % 5 == 0:
        continue
    a = idx * 360.0 / 60.0
    p1 = xy(MINOR_INNER_R, a)
    p2 = xy(MINOR_OUTER_R, a)
    w = round(1.5 * SS)
    draw.line([p1, p2], fill=MINOR_TICK, width=w)
    # 圆头，避免超采样缩小时细刻度末端显得断裂。
    r = w // 2
    for px, py in (p1, p2):
        draw.ellipse((px - r, py - r, px + r, py + r), fill=MINOR_TICK)

# 实心黑胶盘；略暖的黑与参考图一致，外轮廓在此分辨率下自然抗锯齿。
draw.ellipse(
    (
        round((CX - DISC_R) * SS),
        round((CY - DISC_R) * SS),
        round((CX + DISC_R) * SS),
        round((CY + DISC_R) * SS),
    ),
    fill=DISC,
)

img = hi.resize((SIZE, SIZE), Image.Resampling.LANCZOS)

# 极轻的纸面颗粒，避免大块纯色在 AMOLED 上显得像界面占位块。
rng = np.random.default_rng(20261223)
pixels = np.asarray(img).astype(np.float32)
noise = rng.normal(0.0, 0.75, (SIZE, SIZE, 1)).astype(np.float32)
pixels = np.clip(pixels + noise, 0, 255).astype(np.uint8)
img = Image.fromarray(pixels, "RGB")

OUT.mkdir(parents=True, exist_ok=True)
png = OUT / "standby_bg.png"
jpg = OUT / "standby_bg_preview.jpg"
img.save(png)
img.save(jpg, quality=93, subsampling=0, optimize=True)

jpeg = jpg.read_bytes()
out_c = ROOT / "main" / "ui" / "watchface_standby_bg.c"
lines = [
    "// 由 tools/make_standby_watchface_bg.py 生成的 460×460 无字底图；勿手改。",
    "// 纸张底/黑胶盘/两圈细弦/小刻度烘焙在此；小时主刻度与动态橙点由 watchface.c 绘制。",
    '#include "ui/watchface_standby_bg.h"',
    "",
    "const uint8_t watchface_standby_bg_jpeg[] = {",
]
for i in range(0, len(jpeg), 20):
    lines.append("    " + ",".join(f"0x{b:02X}" for b in jpeg[i:i + 20]) + ",")
lines += ["};", "", "const watchface_bg_asset_t watchface_bg_standby = {",
          "    .data = watchface_standby_bg_jpeg,", f"    .size = {len(jpeg)}u,", "};", ""]
out_c.write_text("\n".join(lines), encoding="utf-8", newline="\n")
print(f"PNG {png} ({png.stat().st_size} B)")
print(f"JPEG {jpg} ({len(jpeg)} B) -> {out_c}")
