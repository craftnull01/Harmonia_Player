#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成"全量固件"（单文件、从 0x0 一次烧录完成整片更新）。

把下面这些段按分区表偏移拼进一个 16 MiB 的镜像，其余区域一律填 0xFF：

    0x002000  bootloader.bin            （S31 的 bootloader 偏移是 0x2000，取自 flasher_args.json）
    0x008000  partition-table.bin
    0x010000  <项目名>.bin              （**唯一一份固件**：表世界 + 里世界分支，不含字体）
    0x410000  spiffs/cdrom.bin          （**电脑版工具**镜像：NPCD + crc32 + 长度 + exe；
                                         由 tools/pack_cdrom.py 从本地编译的 exe 生成，不入库；
                                         存在就合并，`--no-cdrom` 可跳过）
    0x600000  spiffs/system.npf         （NPF1 全字库，4.44MiB）

⚠ 2026-11-17 第七次分区重排后**没有 otadata 分区**：启动选择只由 IDF 标准
bootloader 决定（直接启动 `factory`），所以这里也不再合并 `ota_data_initial.bin`
（构建目录的 flasher_args.json 里不会再有它）。

⚠ 2026-11-24 **表里世界二合一**（见 ideas_and_exps/MERGED_FIRMWARE.md）：不再有
单独的里世界固件，`ota_0` 分区（0xC00000）**已不使用**——世界选择改由 App 读
PCF85063A 的 RTC 字节完成。本脚本因此不再合并任何东西到 `ota_0`，它保持 0xFF
（等于把以前遗留的里世界固件擦掉）。

因为 nvs(0x9000)、phy_init(0xF000) 都在镜像范围内且为 0xFF，把它烧到 0x0
就等于"整片擦除后重刷"：**用户配置（nvs）会被清掉**。

⚠ 2026-11-16 起**没有 pldata 分区了**：播放列表已改存 SD 卡文件
`/sdcard/.ecov/pldata.bin`（见 ideas_and_exps/PLDATA_ON_SDCARD.md），整片重刷
**不会**再影响播放列表；要强制重扫就删卡上那个文件（或用设置菜单「立即重新扫描」）。

⚠ 2026-11 起系统字体是 **font 分区里的 NPF1 位图全字库**（运行时 mmap，见
main/core/fonts/font_npf.c 与 ideas_and_exps/NPF_FONT.md），不再编译进固件、
也不再是 TTF；因此本脚本把 spiffs/system.npf 一并合并进来（`--no-font` 可跳过，
跳过时要另外刷字体）。

前提：先构建出目标配置（脚本只做合并，不负责构建）。
用法（在项目根目录）：

    idfc build -t release
    python tools/pack_cdrom.py    # 想让全量固件带上电脑版工具时才需要（生成 spiffs/cdrom.bin）
    python tools/make_full_firmware.py -t release

产物默认写到 dist/<项目名>_<variant>_full.bin，并附 .sha256。
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# 同目录的打包脚本：复用镜像格式（magic/CRC32/长度）的生成与校验逻辑，
# 避免两处各写一份格式定义
sys.path.insert(0, str(Path(__file__).resolve().parent))
import pack_cdrom  # noqa: E402  （需要在 sys.path 调整之后导入）


def parse_size(text: str) -> int:
    """把 '16MB' / '4M' / '0x6000' / '3072' 这类写法统一转成字节数。"""
    text = text.strip()
    if text.lower().startswith("0x"):
        return int(text, 16)
    m = re.fullmatch(r"(\d+)\s*([KMG]?)B?", text, re.IGNORECASE)
    if not m:
        raise ValueError(f"无法解析大小: {text!r}")
    value = int(m.group(1))
    unit = m.group(2).upper()
    scale = {"": 1, "K": 1024, "M": 1024**2, "G": 1024**3}[unit]
    return value * scale


def read_partitions(csv_path: Path) -> dict[str, dict]:
    """读取 partitions.csv，返回 {name: {offset, size}}（忽略注释与空行）。"""
    parts: dict[str, dict] = {}
    for raw in csv_path.read_text(encoding="utf-8").splitlines():
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        cols = [c.strip() for c in line.split(",")]
        if len(cols) < 5:
            continue
        name, _ptype, _subtype, offset, size = cols[:5]
        parts[name] = {"offset": int(offset, 0), "size": parse_size(size)}
    return parts


def fmt_bytes(n: int) -> str:
    return f"{n} B ({n / 1024 / 1024:.2f} MiB)"


def collect_segments(build_dir: Path, flasher: dict, partitions: dict,
                     font_path: Path | None,
                     cdrom_path: Path | None) -> list[tuple[int, str, bytes]]:
    """按偏移收集待合并的数据段。"""
    segments: list[tuple[int, str, bytes]] = []

    # bootloader / 分区表 / 应用：直接复用 ESP-IDF 生成的 flasher_args.json
    # （⚠ S31 的 bootloader 在 0x2000 而不是 0x0，所以这里绝不能写死偏移）
    for offset_str, rel_path in flasher["flash_files"].items():
        path = build_dir / rel_path
        if not path.is_file():
            raise FileNotFoundError(f"缺少构建产物: {path}")
        segments.append((int(offset_str, 0), rel_path, path.read_bytes()))

    # 电脑版工具：NPCD 镜像放 cdrom 分区（格式由 tools/pack_cdrom.py 生成。
    # 这里 parse_image() 会顺带校验 magic/长度/CRC32，坏镜像直接报错，
    # 不会把"头对但本体坏"的镜像烧进分区）
    if cdrom_path is not None:
        if "cdrom" not in partitions:
            raise ValueError("partitions.csv 里没有 cdrom 分区，无法合并电脑版工具")
        image = cdrom_path.read_bytes()
        try:
            _crc, payload_len, _payload = pack_cdrom.parse_image(image)
        except ValueError as exc:
            raise ValueError(f"{cdrom_path} 不是合法的 NPCD 镜像: {exc}") from exc
        if len(image) > partitions["cdrom"]["size"]:
            raise ValueError(
                f"cdrom 镜像 {len(image)} B 超过 cdrom 分区 "
                f"{partitions['cdrom']['size']} B")
        print(f"  电脑版工具 payload {payload_len} B")
        segments.append((partitions["cdrom"]["offset"], str(cdrom_path), image))

    # 字体：NPF1 全字库放 font 分区（裸镜像，偏移从 partitions.csv 读）
    if font_path is not None:
        if "font" not in partitions:
            raise ValueError("partitions.csv 里没有 font 分区，无法合并字体")
        data = font_path.read_bytes()
        if data[:4] != b"NPF1":
            raise ValueError(f"{font_path} 不是 NPF1 字体镜像（magic 不是 NPF1）")
        if len(data) > partitions["font"]["size"]:
            raise ValueError(f"字体镜像 {len(data)} B 超过 font 分区 {partitions['font']['size']} B")
        segments.append((partitions["font"]["offset"], str(font_path), data))

    # 里世界固件已于 2026-11-24 合并进同一个 app（表世界 + 里世界分支），
    # ota_0 分区不再使用，这里不再有第三段 app 镜像。

    segments.sort(key=lambda x: x[0])

    # 防呆：段不得重叠
    for (off_a, name_a, data_a), (off_b, _name_b, _data_b) in zip(segments, segments[1:]):
        end_a = off_a + len(data_a)
        if end_a > off_b:
            raise ValueError(f"数据段重叠: {name_a} 结束于 0x{end_a:X}，下一段起于 0x{off_b:X}")

    # 播放器不得超出 factory 分区（否则会写进 ota_0）
    app_path = build_dir / flasher["app"]["file"]
    if app_path.stat().st_size > partitions["factory"]["size"]:
        raise ValueError(
            f"播放器固件 {app_path.stat().st_size} B 超过 factory 分区 "
            f"{partitions['factory']['size']} B")

    return segments


def verify_image(buf: bytearray, segments: list[tuple[int, str, bytes]], partitions: dict,
                 flasher: dict, has_font: bool, has_cdrom: bool) -> None:
    """检查镜像里的关键 magic 与"必须为空"的区域。"""
    boot_off = int(flasher["bootloader"]["offset"], 0)
    ptab_off = int(flasher["partition-table"]["offset"], 0)
    app_off = int(flasher["app"]["offset"], 0)

    checks = [
        (f"bootloader magic 0xE9 @0x{boot_off:X}", buf[boot_off] == 0xE9),
        (f"分区表 magic AA 50 @0x{ptab_off:X}", buf[ptab_off:ptab_off + 2] == b"\xAA\x50"),
        (f"应用镜像 magic 0xE9 @0x{app_off:X}", buf[app_off] == 0xE9),
        # nvs / phy_init 必须是 0xFF，否则"清配置"不成立
        ("nvs 区为 0xFF", all(b == 0xFF for b in buf[0x9000:0xF000])),
        ("phy_init 区为 0xFF", all(b == 0xFF for b in buf[0xF000:0x10000])),
    ]

    # cdrom 分区：合并了电脑版工具就必须是 NPCD 镜像，没合并就必须是空的
    if "cdrom" in partitions:
        cdrom_off = partitions["cdrom"]["offset"]
        cdrom_size = partitions["cdrom"]["size"]
        if has_cdrom:
            checks.append((f"cdrom 为 NPCD 镜像 @0x{cdrom_off:X}",
                           buf[cdrom_off:cdrom_off + 4] == pack_cdrom.MAGIC))
        else:
            checks.append((f"cdrom 空置（0xFF）@0x{cdrom_off:X}",
                           all(b == 0xFF for b in buf[cdrom_off:cdrom_off + cdrom_size])))

    # 旧的 ota_0（原里世界固件槽）已不使用：镜像里必须保持 0xFF，
    # 这样整片重刷会顺手把以前遗留的里世界固件擦掉。
    if "ota_0" in partitions:
        sync_off = partitions["ota_0"]["offset"]
        sync_size = partitions["ota_0"]["size"]
        checks.append((f"ota_0 空置（0xFF，第二份 app 已废弃）@0x{sync_off:X}",
                       all(b == 0xFF for b in buf[sync_off:sync_off + sync_size])))

    # otadata 分区已于 2026-11-17 删除：启动选择只走 RTC 字节，flasher_args.json 里
    # 不会再有 ota_data_initial.bin。这里不再做 otadata 校验（cdrom 区允许为空）。

    # font 分区：合并了字体就必须是 NPF1 镜像，没合并就必须是空的
    if "font" in partitions:
        font_off = partitions["font"]["offset"]
        font_size = partitions["font"]["size"]
        if has_font:
            checks.append(("font 分区为 NPF1 镜像", buf[font_off:font_off + 4] == b"NPF1"))
        else:
            checks.append(("font 分区空置（0xFF）", all(b == 0xFF for b in buf[font_off:font_off + font_size])))

    failed = [name for name, ok in checks if not ok]
    for name, ok in checks:
        print(f"  [{'OK' if ok else 'FAIL'}] {name}")
    if failed:
        raise SystemExit(f"镜像校验失败: {', '.join(failed)}")

    # 逐段确认字节与源文件完全一致
    for off, name, data in segments:
        if buf[off:off + len(data)] != data:
            raise SystemExit(f"镜像校验失败: {name} 在 0x{off:X} 处字节与源文件不一致")
    print("  [OK] 各数据段与源文件逐字节一致")


def main() -> int:
    parser = argparse.ArgumentParser(
        description="把 bootloader / 分区表 / 固件 / 字体合并成单个全量固件（烧到 0x0）"
    )
    parser.add_argument("-t", "--variant", default="release", help="构建类型（debug/release，默认 release）")
    parser.add_argument("--build-dir", type=Path, default=None, help="构建目录，默认 build/<variant>")
    parser.add_argument("--font", type=Path, default=ROOT / "spiffs" / "system.npf",
                        help="NPF1 字体镜像，默认 spiffs/system.npf")
    parser.add_argument("--no-font", action="store_true", help="不合并字体（font 分区保持 0xFF）")
    parser.add_argument("--cdrom", type=Path, default=None,
                        help="电脑版工具 cdrom 镜像，默认 spiffs/cdrom.bin（存在就合并进 cdrom 分区）")
    parser.add_argument("--no-cdrom", action="store_true",
                        help="不合并电脑版工具（cdrom 分区保持 0xFF；设置→电脑版工具会提示固件未内置）")
    parser.add_argument("-o", "--output", type=Path, default=None, help="输出文件，默认 dist/<项目名>_<variant>_full.bin")
    args = parser.parse_args()

    font_path = None if args.no_font else args.font
    if font_path is not None:
        if not font_path.is_absolute():
            font_path = ROOT / font_path
        if not font_path.is_file():
            print(f"错误：找不到字体镜像 {font_path}\n"
                  f"      生成方法见 tools/font/README.md；或用 --no-font 跳过（之后单独刷字体）",
                  file=sys.stderr)
            return 1

    # 构建目录：2026-11-24 起矩阵只有 variant 一维，目录就是 build/<variant>。
    # ⚠ 必须优先新目录：旧的 build/player.<variant> 可能残留上一个大版本的产物，
    #   之前“有旧目录就用旧目录”的顺序会把旧 app 打进全量镜像。
    variant_dir = ROOT / "build" / args.variant
    player_dir = ROOT / "build" / f"player.{args.variant}"
    if args.build_dir:
        build_dir = args.build_dir
    elif (variant_dir / "flasher_args.json").is_file():
        build_dir = variant_dir
    elif (player_dir / "flasher_args.json").is_file():
        print(f"提示：build/{args.variant} 不存在，使用旧的 {player_dir}", file=sys.stderr)
        build_dir = player_dir
    else:
        build_dir = variant_dir
    flasher_path = build_dir / "flasher_args.json"
    if not flasher_path.is_file():
        print(f"错误：找不到 {flasher_path}\n请先执行：idfc build -t {args.variant}", file=sys.stderr)
        return 1
    flasher = json.loads(flasher_path.read_text(encoding="utf-8"))

    partitions = read_partitions(ROOT / "partitions.csv")
    flash_size = parse_size(flasher["flash_settings"]["flash_size"])

    project = Path(flasher["app"]["file"]).stem
    output = args.output or ROOT / "dist" / f"{project}_{args.variant}_full.bin"
    if not output.is_absolute():
        # 允许 "dist/xxx.bin" 这类相对路径，统一按项目根解析，避免受当前 shell 目录影响
        output = ROOT / output
    output.parent.mkdir(parents=True, exist_ok=True)

    # 电脑版工具：cdrom 分区镜像（tools/pack_cdrom.py 生成）。
    # 默认 spiffs/cdrom.bin 存在就合并；显式 --cdrom 指定但文件不存在 = 报错。
    cdrom_path: Path | None = None
    if not args.no_cdrom:
        cdrom_path = args.cdrom if args.cdrom is not None else (ROOT / "spiffs" / "cdrom.bin")
        if not cdrom_path.is_absolute():
            cdrom_path = ROOT / cdrom_path
        if not cdrom_path.is_file():
            if args.cdrom is not None:
                print(f"错误：找不到 cdrom 镜像 {cdrom_path}"
                      f"（先 `python tools/pack_cdrom.py`，或去掉 --cdrom / 用 --no-cdrom）",
                      file=sys.stderr)
                return 1
            print(f"提示：没有找到 {cdrom_path}，本次不合并 cdrom 分区"
                  f"（想带上就先 `python tools/pack_cdrom.py`；或显式 --no-cdrom 消除本提示）")
            cdrom_path = None

    print(f"构建目录 : {build_dir}")
    print(f"Flash    : {fmt_bytes(flash_size)}")
    print(f"输出     : {output}")
    print(f"电脑版工具 : {cdrom_path if cdrom_path is not None else '（不合并）'}\n")

    segments = collect_segments(build_dir, flasher, partitions, font_path, cdrom_path)

    # 整片预填 0xFF，再把各段覆盖进去；未被覆盖处自然就是"擦除态"
    buf = bytearray(b"\xFF" * flash_size)
    for off, name, data in segments:
        buf[off:off + len(data)] = data
        print(f"  {name:<44} 0x{off:08X}  {fmt_bytes(len(data))}")

    print("\n校验：")
    verify_image(buf, segments, partitions, flasher, font_path is not None,
                 cdrom_path is not None)

    output.write_bytes(buf)
    digest = hashlib.sha256(buf).hexdigest()
    (output.parent / (output.name + ".sha256")).write_text(f"{digest}  {output.name}\n", encoding="utf-8")

    print(f"\n已生成: {output}  ({fmt_bytes(len(buf))})")
    print(f"SHA256: {digest}")
    print("\n烧录（整片，会清空 nvs=用户配置；播放列表在 SD 卡上不受影响）:")
    print(f"  esptool --chip esp32s31 -p COMx write-flash 0x0 \"{output.name}\"")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
