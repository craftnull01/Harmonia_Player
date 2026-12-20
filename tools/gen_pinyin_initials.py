# -*- coding: utf-8 -*-
"""生成「汉字 → 拼音首字母」查找表（供歌曲列表按首字母排序）。

数据来源全部在本机、不需要联网：
- GB2312 一级汉字按拼音排序，用经典的 23 段边界表（BOUNDS/LETTERS）；
- Python 内置 'gbk' 编解码器把 Unicode 汉字映射到 GB2312 码位。

产物：main/core/storage/pinyin_initial_data.h
    稠密表 PINYIN_TABLE[]：下标 = 码点 - 0x4E00，值 0 = 无首字母，
    1..26 = 'A'..'Z'。查表 O(1)，表大小 0x9FFF-0x4E00+1 = 20992 字节。

⚠ 必须同时检查 GB2312 码位第二字节 >= 0xA1：GBK 扩展汉字（如 0xD740）
  数值上也落在边界区间内，但它们不是按拼音排序的（2026-12 踩过）。

用法：python tools/gen_pinyin_initials.py
"""
import os

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "main", "core", "storage", "pinyin_initial_data.h")

FIRST_CP = 0x4E00
LAST_CP = 0x9FFF

# GB2312 一级汉字（0xB0A1~0xD7F8）按拼音分段：23 个字母（无 I/U/V），
# 最后一项 0xD7F9 是 Z 段结束（开区间）。
BOUNDS = [
    0xB0A1, 0xB0C5, 0xB2C1, 0xB4EE, 0xB6EA, 0xB7A2, 0xB8C1, 0xB9FE, 0xBBF7,
    0xBFA6, 0xC0AC, 0xC2E8, 0xC4C3, 0xC5B6, 0xC5BE, 0xC6DA, 0xC8BB, 0xC8F6,
    0xCBFA, 0xCDDA, 0xCEF4, 0xD1B9, 0xD4D1, 0xD7F9,
]
LETTERS = "ABCDEFGHJKLMNOPQRSTWXYZ"


def initial_of_gbk(code):
    """GB2312 一级汉字码位 → 'A'..'Z'；其它返回 None。"""
    if (code & 0xFF) < 0xA1 or code < BOUNDS[0] or code >= BOUNDS[-1]:
        return None
    for i in range(len(LETTERS)):
        if BOUNDS[i] <= code < BOUNDS[i + 1]:
            return LETTERS[i]
    return None


def build_table():
    table = bytearray(LAST_CP - FIRST_CP + 1)
    for cp in range(FIRST_CP, LAST_CP + 1):
        try:
            raw = chr(cp).encode("gbk")
        except UnicodeEncodeError:
            continue
        if len(raw) != 2:
            continue
        letter = initial_of_gbk((raw[0] << 8) | raw[1])
        if letter:
            table[cp - FIRST_CP] = ord(letter) - ord("A") + 1
    return table


def write_header(table):
    lines = [
        "// 由 tools/gen_pinyin_initials.py 生成，**不要手改**（改了就重跑脚本）。",
        "// 数据：GB2312 一级汉字（按拼音排序的经典 23 段边界）× Python 'gbk' 码表。",
        "// 下标 = 码点 - PINYIN_TABLE_FIRST_CP；值 0 = 无首字母，1..26 = 'A'..'Z'。",
        "#pragma once",
        "",
        "#include <stdint.h>",
        "",
        "#define PINYIN_TABLE_FIRST_CP 0x%04Xu" % FIRST_CP,
        "#define PINYIN_TABLE_LAST_CP  0x%04Xu" % LAST_CP,
        "",
        "static const uint8_t PINYIN_TABLE[PINYIN_TABLE_LAST_CP - PINYIN_TABLE_FIRST_CP + 1] = {",
    ]
    per_line = 32
    for i in range(0, len(table), per_line):
        chunk = table[i:i + per_line]
        lines.append("    " + " ".join("%3d," % v for v in chunk))
    lines.append("};")
    lines.append("")
    lines.append("#define PINYIN_TABLE_SIZE "
                 "(sizeof(PINYIN_TABLE) / sizeof(PINYIN_TABLE[0]))")
    lines.append("")

    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    with open(OUT, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("\n".join(lines))


def main():
    table = build_table()
    mapped = sum(1 for v in table if v)
    write_header(table)
    print("汉字数:", mapped, "表大小:", len(table), "B")
    print("写入", OUT)


if __name__ == "__main__":
    main()
