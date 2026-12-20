#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把「电脑版工具」打包成 cdrom 分区镜像（spiffs/cdrom.bin）。

背景
====
固件在**设置 → 电脑版工具**里，可以把 Windows 配套工具
`NightPlayerNanoInfoScanner.exe`（源码在 related_project/MP3InfoScanner2）
导出到 SD 卡根目录，方便用户插卡到电脑上直接运行，批量扫描曲库生成
`.npd` 封面与元数据。

exe 不打进 app 镜像，而是打包成带头的二进制放进 **cdrom 分区**
（partitions.csv 里 @0x410000，0x1F0000 ≈ 1.94MB 的预留数据分区）。

镜像格式（小端、无对齐填充；固件端 main/core/storage/cdrom_tool.c 逐字节对应）
=========================================================================
    偏移  长度  字段
    0     4     magic "NPCD"
    4     4     payload CRC32（标准 zlib CRC32，等价 ESP-IDF esp_rom_crc32_le）
    8     4     payload 长度（字节）
    12    N     payload（exe 原始字节，不做压缩/加密）

用法
====
    # 1) 把编译好的 exe 放到 spiffs/（**不入库**，见 .gitignore）
    #    默认源：spiffs/NightPlayerNanoInfoScanner.exe
    # 2) 生成镜像（默认输出 spiffs/cdrom.bin，**同样不入库**，需要时本地生成）
    python tools/pack_cdrom.py

    # 指定源/输出 / 只校验已有镜像
    python tools/pack_cdrom.py --exe path/to/other.exe -o spiffs/cdrom.bin
    python tools/pack_cdrom.py --verify

    # 3) 单独刷 cdrom 分区（`idfc flash` 只烧 app，不含 cdrom）
    esptool --chip esp32s31 -p COM3 write-flash 0x410000 spiffs/cdrom.bin

⚠ exe 与 cdrom.bin 都**不入库**：新 clone 的仓库里两者都不存在，需要时先编译
related_project/MP3InfoScanner2（Release，产物在
NightPlayerNanoInfoScanner/bin/Release/net48/）得到 exe，再跑本脚本生成镜像。
固件端没烧 cdrom 时，「电脑版工具」页会显示「固件未内置」并提示去烧录。
全量固件 `tools/make_full_firmware.py` 检测到 `spiffs/cdrom.bin` 会自动合并进
0x410000（`--no-cdrom` 可跳过）。
"""

from __future__ import annotations

import argparse
import re
import struct
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# ---- 镜像格式常量（与固件 cdrom_tool.c 一一对应） ----
MAGIC = b"NPCD"
HEADER_FMT = "<4sII"                      # magic / crc32 / file_len
HEADER_SIZE = struct.calcsize(HEADER_FMT)  # = 12
PAYLOAD_MAX = 4 * 1024 * 1024              # 与固件 CDROM_PAYLOAD_MAX 一致

# zlib.crc32 与 ESP-IDF esp_rom_crc32_le 是同一个标准 CRC-32 实现；
# 用标准测试向量自检，防止将来误换成别的多项式。
_CRC32_TEST = zlib.crc32(b"123456789") & 0xFFFFFFFF
assert _CRC32_TEST == 0xCBF43926, f"zlib.crc32 测试向量不符: 0x{_CRC32_TEST:08X}"


def crc32(payload: bytes) -> int:
    """payload 的 CRC32（无符号 32 位）。"""
    return zlib.crc32(payload) & 0xFFFFFFFF


def build_image(payload: bytes) -> bytes:
    """把 payload 打包成 cdrom 镜像（头 + 本体）。"""
    if not payload:
        raise ValueError("payload 为空，不能生成 cdrom 镜像")
    if len(payload) > PAYLOAD_MAX:
        raise ValueError(f"payload {len(payload)} B 超过上限 {PAYLOAD_MAX} B")
    return struct.pack(HEADER_FMT, MAGIC, crc32(payload), len(payload)) + payload


def parse_image(data: bytes) -> tuple[int, int, bytes]:
    """解析镜像，返回 (crc32, file_len, payload)；格式非法时抛 ValueError。

    供 `--verify` 与 make_full_firmware.py 复用。
    """
    if len(data) < HEADER_SIZE:
        raise ValueError(f"镜像只有 {len(data)} B，连 {HEADER_SIZE} B 的头都不够")
    magic, stored_crc, file_len = struct.unpack(HEADER_FMT, data[:HEADER_SIZE])
    if magic != MAGIC:
        raise ValueError(f"magic 不是 {MAGIC!r}（实际 {magic!r}）")
    if file_len == 0 or file_len > PAYLOAD_MAX or file_len != len(data) - HEADER_SIZE:
        raise ValueError(
            f"长度不一致：头里 {file_len} B，实际 {len(data) - HEADER_SIZE} B")
    payload = data[HEADER_SIZE:]
    if crc32(payload) != stored_crc:
        raise ValueError(
            f"CRC32 不符：头里 0x{stored_crc:08X}，实际 0x{crc32(payload):08X}")
    return stored_crc, file_len, payload


def parse_size(text: str) -> int:
    """把 '6M' / '0x6000' / '3072' 这类写法统一转成字节数。"""
    text = text.strip()
    if text.lower().startswith("0x"):
        return int(text, 16)
    m = re.fullmatch(r"(\d+)\s*([KMG]?)B?", text, re.IGNORECASE)
    if not m:
        raise ValueError(f"无法解析大小: {text!r}")
    scale = {"": 1, "K": 1024, "M": 1024**2, "G": 1024**3}[m.group(2).upper()]
    return int(m.group(1)) * scale


def read_cdrom_partition(csv_path: Path) -> tuple[int, int]:
    """从 partitions.csv 读 cdrom 的 (offset, size)。"""
    for raw in csv_path.read_text(encoding="utf-8").splitlines():
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        cols = [c.strip() for c in line.split(",")]
        if len(cols) < 5 or cols[0] != "cdrom":
            continue
        return int(cols[3], 0), parse_size(cols[4])
    raise ValueError(f"{csv_path} 里没有 cdrom 分区")


def fmt_size(n: int) -> str:
    return f"{n} B ({n / 1024 / 1024:.2f} MiB)"


def main() -> int:
    parser = argparse.ArgumentParser(
        description="把电脑版工具打包成 cdrom 分区镜像（magic+CRC32+长度+本体）")
    parser.add_argument("--exe", type=Path,
                        default=ROOT / "spiffs" / "NightPlayerNanoInfoScanner.exe",
                        help="电脑版工具 exe（默认 spiffs/NightPlayerNanoInfoScanner.exe）")
    parser.add_argument("-o", "--output", type=Path,
                        default=ROOT / "spiffs" / "cdrom.bin",
                        help="输出镜像（默认 spiffs/cdrom.bin；不入库，按需生成）")
    parser.add_argument("--verify", action="store_true",
                        help="不生成，只校验 --output 指向的现有镜像")
    args = parser.parse_args()

    out = args.output if args.output.is_absolute() else ROOT / args.output
    offset, part_size = read_cdrom_partition(ROOT / "partitions.csv")

    if args.verify:
        if not out.is_file():
            print(f"错误：找不到镜像 {out}", file=sys.stderr)
            return 1
        try:
            crc, file_len, _payload = parse_image(out.read_bytes())
        except ValueError as exc:
            print(f"[FAIL] {out}: {exc}", file=sys.stderr)
            return 1
        print(f"[OK] {out}")
        print(f"     payload {file_len} B, CRC32 0x{crc:08X}, "
              f"镜像 {HEADER_SIZE + file_len} B")
        if HEADER_SIZE + file_len > part_size:
            print(f"[FAIL] 镜像超过 cdrom 分区 {part_size} B", file=sys.stderr)
            return 1
        return 0

    exe = args.exe if args.exe.is_absolute() else ROOT / args.exe
    if not exe.is_file():
        print(f"错误：找不到电脑版工具 {exe}\n"
              f"      请先编译 related_project/MP3InfoScanner2（Release），把 "
              f"NightPlayerNanoInfoScanner.exe 放到 spiffs/；\n"
              f"      或显式用 --exe 指定路径。", file=sys.stderr)
        return 1

    payload = exe.read_bytes()
    try:
        image = build_image(payload)
    except ValueError as exc:
        print(f"错误：{exc}", file=sys.stderr)
        return 1

    if len(image) > part_size:
        print(f"错误：镜像 {len(image)} B 超过 cdrom 分区 {part_size} B",
              file=sys.stderr)
        return 1

    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(image)

    # 写完立刻按固件端的规则读回校验一遍
    crc, file_len, _ = parse_image(out.read_bytes())
    assert file_len == len(payload)

    print(f"源文件 : {exe}  ({fmt_size(len(payload))})")
    print(f"CRC32  : 0x{crc:08X}")
    print(f"镜像   : {out}  ({fmt_size(len(image))}，头 {HEADER_SIZE} B)")
    print(f"分区   : cdrom @0x{offset:06X}, {fmt_size(part_size)}"
          f"（剩余 {fmt_size(part_size - len(image))}）")
    print("\n[OK] 已生成并通过读回校验")
    print("\n单独刷 cdrom 分区（`idfc flash` 只烧 app，不含 cdrom）:")
    print(f"  esptool --chip esp32s31 -p COMx write-flash 0x{offset:X} "
          f"\"{out.relative_to(ROOT)}\"")
    print("\n或生成含 cdrom 的整片全量固件:")
    print("  python tools/make_full_firmware.py -t release")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
