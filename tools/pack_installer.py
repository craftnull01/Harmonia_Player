#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# SPDX-FileCopyrightText: 2026 ZYFDroid
# SPDX-License-Identifier: Unlicense
"""把「安装器 exe + 固件分区 + manifest」组装成一个可双击的安装包（并打成 zip）。

产物（默认 dist/）：

    dist/NightPlayer安装工具_<版本>/
        NightPlayer安装工具.exe             C#/WPF 安装器（related_project/NightPlayerInstaller）
        tools/esptool.exe                   随包分发的 esptool（找不到时只提示，不阻断）
        firmware/manifest.json              分区表元数据（安装器按它决定写哪里、写什么）
        firmware/bootloader.bin
        firmware/partition-table.bin
        firmware/factory.bin                app 分区（表世界 + 里世界分支）
        firmware/cdrom.bin                  电脑版工具镜像（可选）
        firmware/font.npf                   系统字库（可选）
        安装说明.txt
    dist/NightPlayer安装工具_<版本>.zip     上面整个目录的压缩包

用法：

    python tools/pack_installer.py -t release              # 构建安装器 + 组装包 + 打 zip
    python tools/pack_installer.py -t release --skip-build # 用已有的安装器 exe
    python tools/pack_installer.py -t release --no-cdrom --no-font

说明：
- 偏移和文件都从 build/<variant>/flasher_args.json 与 partitions.csv 读，不写死；
- 每个文件都会算 sha256 写进 manifest，安装器刷写前会校验；
- 「恢复出厂设置」= 把 nvs 分区写成 0xFF（安装器现场生成 24KB 全 0xFF 文件），
  用户不勾选时完全不动 nvs，所以从旧版升级不会丢设置；
- 安装器的 exe 文件名、窗口标题、目标设备名、各页文案、图标/图片路径都来自
  related_project/NightPlayerInstaller/NightPlayerInstaller/branding.json
  （本脚本把它写进 manifest 的 installer 段，安装器运行时读取），
  所以改那份配置 + 换 assets 素材就能把安装器改造成其它项目的安装器。
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile
from datetime import datetime
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
INSTALLER_PROJECT = ROOT / "related_project" / "NightPlayerInstaller"
INSTALLER_CSPROJ = INSTALLER_PROJECT / "NightPlayerInstaller" / "NightPlayerInstaller.csproj"
INSTALLER_EXE = INSTALLER_PROJECT / "NightPlayerInstaller" / "bin" / "Release" / "NightPlayerInstaller.exe"
# 安装器的品牌配置（窗口标题/目标设备名/文案/图标与图片路径）；同一份文件也被编进 exe 当默认值
BRANDING_JSON = INSTALLER_PROJECT / "NightPlayerInstaller" / "branding.json"

# 用户双击的那个 exe 的最终文件名（中文、放包根目录）；可用 branding.json 的
# installer_exe_name 覆盖，这样换项目时连 exe 文件名都不用改脚本
INSTALLER_DISPLAY_NAME = "NightPlayer安装工具.exe"

# manifest 里每个分区的显示名（安装器进度行会显示）
STEP_TITLES = {
    "bootloader": "bootloader",
    "partition-table": "分区表",
    "factory": "主固件",
    "cdrom": "电脑版工具",
    "font": "系统字库",
}


def fmt_bytes(n: int) -> str:
    if n >= 1024 * 1024:
        return f"{n / 1024 / 1024:.1f} MiB"
    if n >= 1024:
        return f"{n / 1024:.1f} KiB"
    return f"{n} B"


def parse_size(text: str) -> int:
    """'16MB' / '0x400000' / '4M' / '1M' 统一转成字节数。"""
    text = str(text).strip()
    if text.lower().startswith("0x"):
        return int(text, 16)
    m = re.fullmatch(r"(\d+)\s*([kKmMgG]?)", text)
    if not m:
        raise ValueError(f"无法解析大小：{text}")
    value = int(m.group(1))
    unit = m.group(2).upper()
    return value * {"": 1, "K": 1024, "M": 1024 * 1024, "G": 1024 * 1024 * 1024}[unit]


def read_partitions(csv_path: Path) -> dict[str, dict]:
    """读取 partitions.csv → {name: {offset, size, type, subtype}}（忽略注释与空行）。"""
    partitions: dict[str, dict] = {}
    for line in csv_path.read_text(encoding="utf-8").splitlines():
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        fields = [f.strip() for f in line.split(",")]
        if len(fields) < 5:
            continue
        name, ptype, subtype, offset, size = fields[:5]
        partitions[name] = {
            "type": ptype,
            "subtype": subtype,
            "offset": parse_size(offset),
            "size": parse_size(size),
        }
    return partitions


def project_version() -> str:
    """从 CMakeLists.txt 的 PROJECT_VER 取版本号，取不到再退回 Kconfig 默认值。"""
    cmake = ROOT / "CMakeLists.txt"
    if cmake.is_file():
        m = re.search(r'set\(PROJECT_VER\s+"([^"]+)"\)', cmake.read_text(encoding="utf-8"))
        if m:
            return m.group(1)
    kconfig = ROOT / "main" / "Kconfig.projbuild"
    if kconfig.is_file():
        text = kconfig.read_text(encoding="utf-8")
        m = re.search(r'config FIRMWARE_VERSION_STRING.*?default\s+"([^"]+)"', text, re.S)
        if m:
            return m.group(1)
    return "dev"


def find_on_path(exe: str) -> Path | None:
    found = shutil.which(exe)
    return Path(found) if found else None


def load_branding() -> dict:
    """读安装器的品牌配置（安装器外观/文案的唯一事实源）。

    内容会原样写进 manifest 的 installer 段，安装器运行时用它覆盖编进 exe 的默认值。
    所以「改 branding.json + 换 assets 里的图标/图片 + 重新打包」就能把安装器
    改造成其它项目的安装器，不需要动安装器代码。
    以 _ 开头的键只是文件内注释，installer_exe_name 只在本脚本里用来定 exe 文件名。
    """
    if not BRANDING_JSON.is_file():
        print(f"提示：没有 {BRANDING_JSON}，安装器将使用内置默认文案")
        return {}
    try:
        data = json.loads(BRANDING_JSON.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        raise SystemExit(f"错误：{BRANDING_JSON} 不是合法 JSON：{exc}")
    if not isinstance(data, dict):
        raise SystemExit(f"错误：{BRANDING_JSON} 顶层必须是对象")
    return data


def build_installer() -> int:
    """调用 dotnet build（优先）或 MSBuild 构建安装器 exe。"""
    print("构建安装器（Release）…")
    dotnet = shutil.which("dotnet")
    if dotnet:
        cmd = [dotnet, "build", str(INSTALLER_CSPROJ), "-c", "Release", "-v", "m"]
    else:
        msbuild = _find_msbuild()
        if not msbuild:
            print("错误：既没有 dotnet 也没有 MSBuild，无法构建安装器（可先手动构建后用 --skip-build）",
                  file=sys.stderr)
            return 1
        cmd = [str(msbuild), str(INSTALLER_CSPROJ), "/restore", "/p:Configuration=Release", "/v:m"]

    result = subprocess.run(cmd, cwd=str(INSTALLER_PROJECT))
    if result.returncode != 0:
        print("错误：安装器构建失败", file=sys.stderr)
        return result.returncode
    if not INSTALLER_EXE.is_file():
        print(f"错误：构建完成但找不到 {INSTALLER_EXE}", file=sys.stderr)
        return 1
    return 0


def _find_msbuild() -> Path | None:
    vswhere = Path(r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe")
    if vswhere.is_file():
        try:
            out = subprocess.run(
                [str(vswhere), "-latest", "-requires", "Microsoft.Component.MSBuild",
                 "-find", r"MSBuild\**\Bin\MSBuild.exe"],
                capture_output=True, text=True).stdout.strip().splitlines()
            for line in out:
                if line.lower().endswith("msbuild.exe"):
                    return Path(line)
        except Exception:
            pass
    return None


def sha256_of(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def check_magic(path: Path, expect: bytes, what: str) -> None:
    with path.open("rb") as f:
        head = f.read(len(expect))
    if head != expect:
        raise ValueError(f"{what} 的头部不是 {expect!r}（读到 {head!r}）：{path}")


def main() -> int:
    parser = argparse.ArgumentParser(description="组装 NightPlayer 电脑版安装包（安装器 + 固件 + manifest）")
    parser.add_argument("-t", "--variant", default="release", help="构建类型（debug/release，默认 release）")
    parser.add_argument("--build-dir", type=Path, default=None, help="构建目录，默认 build/<variant>")
    parser.add_argument("--font", type=Path, default=None, help="NPF1 字体镜像，默认 spiffs/system.npf")
    parser.add_argument("--no-font", action="store_true", help="不打包字体（安装器不会写 font 分区）")
    parser.add_argument("--cdrom", type=Path, default=None,
                        help="电脑版工具镜像，默认 spiffs/cdrom.bin（存在就打包）")
    parser.add_argument("--no-cdrom", action="store_true", help="不打包电脑版工具")
    parser.add_argument("--esptool", type=Path, default=None,
                        help="esptool.exe 路径，默认从 PATH 找；找不到时包里不带（安装器会提示）")
    parser.add_argument("--installer-exe", type=Path, default=None, help="安装器 exe 路径（默认构建产物）")
    parser.add_argument("--skip-build", action="store_true", help="不重新构建安装器，直接用现有 exe")
    parser.add_argument("--version", default=None, help="固件版本号（默认取 CMakeLists 的 PROJECT_VER）")
    parser.add_argument("--name", default=None, help="安装包目录名（默认 NightPlayerInstaller_<版本>）")
    parser.add_argument("-o", "--output-dir", type=Path, default=None, help="输出目录，默认 dist/")
    parser.add_argument("--no-zip", action="store_true", help="只生成目录，不打包 zip")
    args = parser.parse_args()

    # 品牌配置：决定 exe 文件名、包目录名，以及写进 manifest 的安装器界面文案
    branding = load_branding()
    installer_exe_name = str(branding.get("installer_exe_name") or INSTALLER_DISPLAY_NAME)
    installer_section = {
        key: value for key, value in branding.items()
        if not key.startswith("_") and key != "installer_exe_name"
    }

    # ------------------------------------------------------------------ 构建
    if not args.skip_build:
        code = build_installer()
        if code != 0:
            return code
    installer_exe = (args.installer_exe or INSTALLER_EXE)
    if not installer_exe.is_file():
        print(f"错误：找不到安装器 exe：{installer_exe}\n"
              f"      先构建：dotnet build \"{INSTALLER_CSPROJ}\" -c Release（或去掉 --skip-build）",
              file=sys.stderr)
        return 1

    # ------------------------------------------------------------------ 固件产物
    variant_dir = ROOT / "build" / args.variant
    build_dir = args.build_dir or variant_dir
    flasher_path = build_dir / "flasher_args.json"
    if not flasher_path.is_file():
        print(f"错误：找不到 {flasher_path}\n请先执行：idfc build -t {args.variant}", file=sys.stderr)
        return 1
    flasher = json.loads(flasher_path.read_text(encoding="utf-8"))
    partitions = read_partitions(ROOT / "partitions.csv")

    version = args.version or project_version()
    package_name = args.name or f"{Path(installer_exe_name).stem}_{version}"
    output_dir = (args.output_dir or ROOT / "dist")
    if not output_dir.is_absolute():
        output_dir = (ROOT / output_dir).resolve()
    package_dir = output_dir / package_name
    tools_dir = package_dir / "tools"
    firmware_dir = package_dir / "firmware"

    # 清掉旧包，避免上一次的残留文件混进来
    if package_dir.exists():
        shutil.rmtree(package_dir)
    tools_dir.mkdir(parents=True, exist_ok=True)
    firmware_dir.mkdir(parents=True, exist_ok=True)

    # ------------------------------------------------------------------ 分区 → 步骤
    steps: list[dict] = []

    def add_step(step_id: str, src: Path, offset: int, dst_name: str, magic: bytes | None) -> Path:
        dst = firmware_dir / dst_name
        shutil.copy2(src, dst)
        if magic is not None:
            check_magic(dst, magic, f"{step_id} 镜像")
        steps.append({
            "id": step_id,
            "title": STEP_TITLES.get(step_id, step_id),
            "offset": f"0x{offset:X}",
            "file": dst_name,
            "size": dst.stat().st_size,
            "sha256": sha256_of(dst),
        })
        return dst

    # bootloader / 分区表 / app：偏移与文件名以 flasher_args.json 为准
    for key, dst_name, magic in (
        ("bootloader", "bootloader.bin", b"\xE9"),
        ("partition-table", "partition-table.bin", b"\xAA\x50"),
        ("app", "factory.bin", b"\xE9"),
    ):
        entry = flasher.get(key)
        if not entry:
            print(f"错误：flasher_args.json 里没有 {key}", file=sys.stderr)
            return 1
        src = (build_dir / entry["file"]).resolve()
        if not src.is_file():
            print(f"错误：找不到 {src}", file=sys.stderr)
            return 1
        offset = int(entry["offset"], 16) if isinstance(entry["offset"], str) else int(entry["offset"])
        step_id = "factory" if key == "app" else key
        # 检查 app 不超出 factory 分区
        if step_id == "factory" and src.stat().st_size > partitions["factory"]["size"]:
            print(f"错误：固件 {src.stat().st_size} B 超过 factory 分区 {partitions['factory']['size']} B",
                  file=sys.stderr)
            return 1
        add_step(step_id, src, offset, dst_name, magic)

    # cdrom（电脑版工具）：可选
    cdrom_src = None
    if not args.no_cdrom:
        cdrom_src = args.cdrom or (ROOT / "spiffs" / "cdrom.bin")
        if not cdrom_src.is_absolute():
            cdrom_src = ROOT / cdrom_src
        if cdrom_src.is_file():
            if "cdrom" not in partitions:
                print("错误：partitions.csv 里没有 cdrom 分区", file=sys.stderr)
                return 1
            if cdrom_src.stat().st_size > partitions["cdrom"]["size"]:
                print(f"错误：cdrom 镜像 {cdrom_src.stat().st_size} B 超过分区 "
                      f"{partitions['cdrom']['size']} B", file=sys.stderr)
                return 1
            add_step("cdrom", cdrom_src, partitions["cdrom"]["offset"], "cdrom.bin", b"NPCD")
        else:
            print(f"提示：没有 {cdrom_src}，本次不打包电脑版工具（先 python tools/pack_cdrom.py）")

    # font（系统字库）：可选
    if not args.no_font:
        font_src = args.font or (ROOT / "spiffs" / "system.npf")
        if not font_src.is_absolute():
            font_src = ROOT / font_src
        if not font_src.is_file():
            print(f"错误：找不到字体镜像 {font_src}\n"
                  f"      先运行 python tools/font/npf_build.py 生成（不入库），"
                  f"或用 --no-font 跳过", file=sys.stderr)
            return 1
        if font_src.stat().st_size > partitions["font"]["size"]:
            print(f"错误：字体 {font_src.stat().st_size} B 超过 font 分区 {partitions['font']['size']} B",
                  file=sys.stderr)
            return 1
        add_step("font", font_src, partitions["font"]["offset"], "font.npf", b"NPF1")

    # 偏移必须严格递增且不重叠（安装器会按 offset 排序刷写）
    steps.sort(key=lambda s: int(s["offset"], 16))
    for a, b in zip(steps, steps[1:]):
        if int(a["offset"], 16) + a["size"] > int(b["offset"], 16):
            print(f"错误：{a['id']} 与 {b['id']} 的区间重叠", file=sys.stderr)
            return 1

    # 恢复出厂设置 = 把 nvs 写成 0xFF（安装器现场生成），不动其它分区
    factory_reset_steps = []
    if "nvs" in partitions:
        factory_reset_steps.append({
            "id": "nvs",
            "title": "NVS 分区（清空设置）",
            "offset": f"0x{partitions['nvs']['offset']:X}",
            "size": partitions["nvs"]["size"],
            "fill": "0xFF",
        })

    # ------------------------------------------------------------------ 工具文件
    # 最外层只有：安装器 exe / 安装说明.txt / tools\ / firmware\
    shutil.copy2(installer_exe, package_dir / installer_exe_name)

    esptool_src = args.esptool or find_on_path("esptool.exe") or find_on_path("esptool")
    if esptool_src and Path(esptool_src).is_file():
        shutil.copy2(esptool_src, tools_dir / "esptool.exe")
        esptool_note = str(esptool_src)
    else:
        esptool_note = "（未找到，包里不带 esptool.exe）"
        print("提示：PATH 里没有 esptool.exe，安装包里不会带它。\n"
              "      装包前把 esptool.exe 放到 tools\\ 里，或用 --esptool <路径> 指定。")

    # ------------------------------------------------------------------ manifest
    flash_settings = flasher.get("flash_settings", {})
    manifest = {
        "schema": 1,
        "product": "NightPlayer",
        "version": version,
        "build_type": args.variant,
        "built_at": datetime.now().astimezone().isoformat(timespec="seconds"),
        "chip": flasher.get("extra_esptool_args", {}).get("chip", "esp32s31"),
        "flash": {
            "mode": flash_settings.get("flash_mode", "dio"),
            "freq": flash_settings.get("flash_freq", "80m"),
            "size": flash_settings.get("flash_size", "16MB"),
            # 0 = 不传 --baud（USB-Serial/JTAG 下波特率没有实际意义，用默认最稳）
            "baud": 0,
        },
        "esptool": {"path": "esptool.exe", "min_version": "5.6"},
        "steps": steps,
        "factory_reset": {"steps": factory_reset_steps},
    }
    # 安装器界面文案（来自 branding.json）：安装器运行时用它覆盖内置默认值，
    # 事后手改这一段也能换标题/设备名/说明文字
    if installer_section:
        manifest["installer"] = installer_section
    manifest_path = firmware_dir / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    # 给最终用户看的简短说明（含「不想用 exe 时」的手动刷入命令，命令由 manifest 现场拼出来，
    # 换分区/换字体后不会和实际包内容脱节）
    manual_pairs = " ".join(f"{s['offset']} firmware\\{s['file']}" for s in steps)
    manual_cmd = (
        f".\\tools\\esptool.exe --chip {manifest['chip']} -p COMx "
        f"--before default-reset --after hard-reset "
        f"write-flash --flash-mode {manifest['flash']['mode']} "
        f"--flash-size {manifest['flash']['size']} --flash-freq {manifest['flash']['freq']} "
        f"{manual_pairs}"
    )
    # 说明文字里的设备名（品牌配置里写的那个）
    device = str(installer_section.get("target_device_name") or "设备")
    readme = f"""{manifest['product']} 固件安装包 {version}（{args.variant}）
目标设备：{device}

怎么用：
  1. 解压整个压缩包（不要只把 exe 拖出来运行）；
  2. 双击「{installer_exe_name}」；
  3. 按提示把 {device} 用 USB-C 线连到电脑，等它识别出设备；
  4. 点「下一步」，确认端口与芯片信息后点「开始刷入」，等待完成。

升级说明：
  · 默认不会清空设置（不勾「清空NVS分区」即可保留音量/亮度/EQ/蓝牙配对等）；
  · 播放列表存在 SD 卡上，刷固件不会删除。

文件说明：
  {installer_exe_name}   安装器（会自动调用 tools\\esptool.exe）
  tools\\esptool.exe                刷写引擎
  firmware\\manifest.json           分区与校验信息（安装器据此刷写）
  firmware\\*.bin / *.npf           各分区数据

------------------------------------------------------------------
手动刷入（不想用安装器 / 安装器跑不起来时）

  需要 esptool 5.6 或更新（本目录的 tools\\esptool.exe 就是，直接用它）。
  把命令里的 COMx 换成你电脑上实际出现的串口（设备管理器 → 端口）。

  1) 打开 PowerShell，进入本目录（能看到「{installer_exe_name}」的那一层），执行：

     {manual_cmd}

     参数含义：--before default-reset 自动让芯片进下载模式，
     --after hard-reset 刷完自动重启；write-flash 后面的
     「偏移 文件」按 manifest 排列（bootloader/分区表/主固件/
     电脑版工具/系统字库）。

  2) 如果要顺便恢复出厂设置（清空 {device} 的设置），再执行一条把 nvs
     写成 0xFF 的命令（Python 只用来生成 24 KiB 的 0xFF 文件）：

     python -c "open('erase_nvs.bin','wb').write(b'\\xff'*24576)"
     .\\tools\\esptool.exe --chip {manifest['chip']} -p COMx write-flash 0x9000 erase_nvs.bin

     不执行这一步就保留原有设置（升级推荐）。

  3) 刷完看到 "Hash of data verified." 即成功，设备会自动重启。

生成时间：{manifest["built_at"]}
"""
    (package_dir / "安装说明.txt").write_text(readme, encoding="utf-8")

    # ------------------------------------------------------------------ 汇总
    total = sum(s["size"] for s in steps)
    print()
    print(f"安装包目录 : {package_dir}")
    print(f"固件版本   : {version}（{args.variant}）")
    print(f"安装器     : {installer_exe_name}（品牌配置 branding.json）")
    print(f"芯片       : {manifest['chip']}")
    print(f"esptool    : {esptool_note}")
    print(f"步骤       : {len(steps)} 段，共 {fmt_bytes(total)}")
    for s in steps:
        print(f"  {s['offset']:<10} {fmt_bytes(s['size']):>10}  {s['title']:<10} {s['file']}")
    if factory_reset_steps:
        print(f"恢复出厂   : 把 {factory_reset_steps[0]['offset']} 起的 "
              f"{fmt_bytes(factory_reset_steps[0]['size'])}（nvs）写成 0xFF")

    # ------------------------------------------------------------------ zip
    if not args.no_zip:
        zip_path = output_dir / f"{package_name}.zip"
        if zip_path.exists():
            zip_path.unlink()
        with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
            for path in sorted(package_dir.rglob("*")):
                if path.is_file():
                    zf.write(path, arcname=str(Path(package_name) / path.relative_to(package_dir)))
        digest = sha256_of(zip_path)
        (output_dir / f"{package_name}.zip.sha256").write_text(
            f"{digest}  {zip_path.name}\n", encoding="utf-8")
        print(f"\n压缩包     : {zip_path}  ({fmt_bytes(zip_path.stat().st_size)})")
        print(f"SHA256     : {digest}")

    print(f"\n完成。安装器界面自检：\"{package_dir / installer_exe_name}\" --simulate")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
