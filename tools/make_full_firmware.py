#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把 Harmonia Player 的 release 产物打包成可从 0x0 一次烧录的 16 MiB 完整固件。

镜像布局（偏移取自 flasher_args.json 与 partitions.csv，不在脚本中写死）：

    0x002000  bootloader.bin        ESP32-S31 引导
    0x008000  partition-table.bin   分区表
    0x010000  Harmonia_Player.bin   应用（交互域 + 飞地共用）
    0x600000  spiffs/system.npf     NPF1 中文点阵全字库

其余字节全部为 0xFF。nvs（0x9000）也保持擦除态，所以整片烧录会恢复默认配置；
播放列表保存在 SD 卡，不受影响。cdrom 分区未使用，coredump 分区的调试数据也不会
打进发布镜像。

前提：先按规定完成 release 构建。本脚本只做校验、拼接和计算校验和，不触发构建。

用法（项目根目录）：

    python tools/make_full_firmware.py

默认生成 dist/Harmonia_Player_release_full.bin 及同名 .sha256。
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def parse_size(text: str) -> int:
    """把 '16MB' / '6M' / '0x6000' / '3072' 转成字节数。"""
    text = text.strip()
    if text.lower().startswith("0x"):
        return int(text, 16)
    match = re.fullmatch(r"(\d+)\s*([KMG]?)B?", text, re.IGNORECASE)
    if not match:
        raise ValueError(f"无法解析大小: {text!r}")
    scale = {"": 1, "K": 1024, "M": 1024**2, "G": 1024**3}[match.group(2).upper()]
    return int(match.group(1)) * scale


def read_partitions(csv_path: Path) -> dict[str, dict[str, int]]:
    """读取 partitions.csv，返回 {name: {offset, size}}。"""
    partitions: dict[str, dict[str, int]] = {}
    for raw in csv_path.read_text(encoding="utf-8").splitlines():
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        cols = [col.strip() for col in line.split(",")]
        if len(cols) < 5:
            continue
        name, _ptype, _subtype, offset, size = cols[:5]
        partitions[name] = {"offset": int(offset, 0), "size": parse_size(size)}
    return partitions


def fmt_bytes(value: int) -> str:
    return f"{value:,} B ({value / 1024 / 1024:.2f} MiB)"


def collect_segments(
    build_dir: Path,
    flasher: dict,
    partitions: dict[str, dict[str, int]],
    font_path: Path | None,
) -> list[tuple[int, str, bytes]]:
    """收集待写入镜像的数据段，并检查分区边界与段间重叠。"""
    segments: list[tuple[int, str, bytes]] = []

    # bootloader / partition-table / app 都来自 IDF 自己生成的烧录清单，尤其
    # bootloader 在 S31 上是 0x2000；不能假设它位于 0x0 或 0x1000。
    for offset_text, rel_path in flasher["flash_files"].items():
        source = build_dir / rel_path
        if not source.is_file():
            raise FileNotFoundError(f"缺少构建产物: {source}")
        segments.append((int(offset_text, 0), rel_path, source.read_bytes()))

    app_file = flasher["app"]["file"]
    app_size = (build_dir / app_file).stat().st_size
    factory = partitions["factory"]
    if app_size > factory["size"]:
        raise ValueError(
            f"应用 {app_size:,} B 超过 factory 分区 {factory['size']:,} B"
        )
    if int(flasher["app"]["offset"], 0) != factory["offset"]:
        raise ValueError("flasher_args.json 的 app 偏移与 partitions.csv 的 factory 不一致")

    if font_path is not None:
        font_offset = partitions["font"]["offset"]
        font_size = partitions["font"]["size"]
        data = font_path.read_bytes()
        if data[:4] != b"NPF1":
            raise ValueError(f"{font_path} 不是 NPF1 字体镜像（magic 不是 NPF1）")
        if len(data) > font_size:
            raise ValueError(
                f"字体镜像 {len(data):,} B 超过 font 分区 {font_size:,} B"
            )
        segments.append((font_offset, str(font_path), data))

    segments.sort(key=lambda seg: seg[0])
    for (off_a, name_a, data_a), (off_b, name_b, _data_b) in zip(
        segments, segments[1:]
    ):
        end_a = off_a + len(data_a)
        if end_a > off_b:
            raise ValueError(
                f"数据段重叠: {name_a} 结束于 0x{end_a:X}，{name_b} 从 0x{off_b:X} 开始"
            )
    return segments


def verify_image(
    buf: bytearray,
    segments: list[tuple[int, str, bytes]],
    partitions: dict[str, dict[str, int]],
    flasher: dict,
    font_used: bool,
) -> list[str]:
    """检查关键 magic、源文件一致性、空白区与 NPF1 字体。"""
    boot_off = int(flasher["bootloader"]["offset"], 0)
    ptab_off = int(flasher["partition-table"]["offset"], 0)
    app_off = int(flasher["app"]["offset"], 0)
    checks: list[tuple[str, bool]] = [
        (f"bootloader magic 0xE9 @0x{boot_off:X}", buf[boot_off] == 0xE9),
        (
            f"partition-table magic 0xAA50 @0x{ptab_off:X}",
            buf[ptab_off:ptab_off + 2] == b"\xAA\x50",
        ),
        (f"app magic 0xE9 @0x{app_off:X}", buf[app_off] == 0xE9),
    ]

    if "nvs" in partitions:
        p = partitions["nvs"]
        checks.append(
            ("nvs 清空为 0xFF", all(b == 0xFF for b in buf[p["offset"]:p["offset"] + p["size"]]))
        )
    if "font" in partitions:
        p = partitions["font"]
        if font_used:
            checks.append(("font 分区为 NPF1 镜像", buf[p["offset"]:p["offset"] + 4] == b"NPF1"))
        else:
            checks.append(
                ("font 分区空置（0xFF）", all(b == 0xFF for b in buf[p["offset"]:p["offset"] + p["size"]]))
            )
    # coredump / cdrom 不属于完整发布镜像：后者尚未接线，前者可能含上次真机崩溃现场。
    for name in ("coredump", "cdrom"):
        if name in partitions:
            p = partitions[name]
            checks.append(
                (f"{name} 分区空置（0xFF）", all(b == 0xFF for b in buf[p["offset"]:p["offset"] + p["size"]]))
            )

    failed = [name for name, ok in checks if not ok]
    for name, ok in checks:
        print(f"  [{'OK' if ok else 'FAIL'}] {name}")
    if failed:
        raise ValueError("镜像校验失败: " + ", ".join(failed))

    for off, name, data in segments:
        if buf[off:off + len(data)] != data:
            raise ValueError(f"镜像校验失败: {name} 在 0x{off:X} 处字节与源文件不一致")
    print("  [OK] 各数据段与源文件逐字节一致")

    # 除显式合并的段以外必须全部为 0xFF，避免把调试/旧固件残留带进发布镜像。
    covered = bytearray(len(buf))
    for off, _name, data in segments:
        covered[off:off + len(data)] = b"\x01" * len(data)
    stray = [i for i, (mark, value) in enumerate(zip(covered, buf)) if not mark and value != 0xFF]
    if stray:
        raise ValueError(f"镜像校验失败: 未使用区域发现非 0xFF 字节（首处 0x{stray[0]:X}）")
    print("  [OK] 未使用区域全部为 0xFF")
    return [name for name, _ok in checks]


def main() -> int:
    parser = argparse.ArgumentParser(
        description="把 Harmonia Player release 固件、字体、引导与分区表拼成 16 MiB 完整固件"
    )
    parser.add_argument(
        "-t",
        "--variant",
        choices=("release",),
        default="release",
        help="构建类型（本项目只发布 release）",
    )
    parser.add_argument("--build-dir", type=Path, default=None, help="默认 build/release")
    parser.add_argument(
        "--font",
        type=Path,
        default=ROOT / "spiffs" / "system.npf",
        help="NPF1 字体镜像（默认 spiffs/system.npf）",
    )
    parser.add_argument("--no-font", action="store_true", help="不合并字体（font 分区保持 0xFF）")
    parser.add_argument(
        "-o",
        "--output",
        type=Path,
        default=None,
        help="输出路径，默认 dist/Harmonia_Player_release_full.bin",
    )
    args = parser.parse_args()

    build_dir = args.build_dir if args.build_dir is not None else ROOT / "build" / args.variant
    if not build_dir.is_absolute():
        build_dir = ROOT / build_dir
    if not (build_dir / "flasher_args.json").is_file():
        print(f"错误：找不到 {build_dir / 'flasher_args.json'}\n请先完成 release 构建。", file=sys.stderr)
        return 1
    flasher = json.loads((build_dir / "flasher_args.json").read_text(encoding="utf-8"))

    partitions = read_partitions(ROOT / "partitions.csv")
    flash_size = parse_size(flasher["flash_settings"]["flash_size"])

    font_path: Path | None = None
    if not args.no_font:
        font_path = args.font if args.font.is_absolute() else ROOT / args.font
        if not font_path.is_file():
            print(
                f"错误：找不到字体镜像 {font_path}\n"
                "      请先生成 spiffs/system.npf，或用 --no-font 跳过字体。",
                file=sys.stderr,
            )
            return 1

    project = Path(flasher["app"]["file"]).stem
    output = args.output or ROOT / "dist" / f"{project}_{args.variant}_full.bin"
    if not output.is_absolute():
        output = ROOT / output

    print(f"构建目录 : {build_dir}")
    print(f"Flash    : {fmt_bytes(flash_size)}")
    print(f"输出     : {output}")
    print(f"字体     : {font_path if font_path is not None else '（不合并）'}")

    try:
        segments = collect_segments(build_dir, flasher, partitions, font_path)
    except (OSError, ValueError, KeyError) as exc:
        print(f"错误：{exc}", file=sys.stderr)
        return 1

    buf = bytearray(b"\xFF" * flash_size)
    for offset, name, data in segments:
        if offset < 0 or offset + len(data) > len(buf):
            print(f"错误：{name} 超出 {fmt_bytes(flash_size)} 镜像范围", file=sys.stderr)
            return 1
        buf[offset:offset + len(data)] = data
        print(f"  {name:<44} 0x{offset:08X}  {fmt_bytes(len(data))}")

    print("\n校验：")
    try:
        verify_image(buf, segments, partitions, flasher, font_path is not None)
    except ValueError as exc:
        print(f"错误：{exc}", file=sys.stderr)
        return 1

    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(buf)
    digest = hashlib.sha256(buf).hexdigest()
    checksum_file = output.with_name(output.name + ".sha256")
    checksum_file.write_text(f"{digest}  {output.name}\n", encoding="utf-8")

    print(f"\n已生成: {output}  ({fmt_bytes(len(buf))})")
    print(f"SHA256: {digest}")
    print("\n整片烧录（会清空 NVS 配置；播放列表在 SD 卡上不受影响）：")
    print(f'  python -m esptool --chip esp32s31 -p COMx write_flash 0x0 "{output}"')
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
