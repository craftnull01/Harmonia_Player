#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""许可证配置检查（MIT + Unlicense 混合许可）。

检查对象：`git ls-files --cached --others --exclude-standard`
（即仓库里所有**未被 .gitignore 忽略**的文件，含已跟踪与未跟踪）。

检查内容：
  1. 每个文件都能确定许可：要么文件头有 SPDX 头，要么被 REUSE.toml 的
     [[annotations]] 命中；
  2. 文件头与 REUSE.toml 的许可不矛盾；
  3. 同一文件被多条**同长度**路径模式命中且许可不同 = 矛盾；
  4. SPDX 标识合法（在允许清单内）；
  5. LICENSES/MIT.txt、LICENSES/Unlicense.txt 存在；
  6. REUSE.toml 里的路径模式没有"谁都没命中"的陈旧条目（warning）。

匹配规则：最长（最具体）的路径模式优先。glob 支持 `**`、`*`、`?`、`[abc]`；
`**/` 可以匹配零层目录，所以 `**/*.md` 能命中根目录的 README.md。

许可正文（LICENSES/、LICENSE、COPYING、*LICENSE*）不参与"必须标注"检查。

用法：
  python tools/license/spdx_check.py
  python tools/license/spdx_check.py --json
  python tools/license/spdx_check.py --root . --verbose
退出码：0 = 全部通过；1 = 有错误；2 = 工具/配置本身无法运行。
"""
from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Iterable

try:
    import tomllib  # Python 3.11+
except ModuleNotFoundError:  # pragma: no cover
    tomllib = None

# 允许出现的 SPDX 标识（本项目实际用到的集合）。
# 第三方组件的许可正文随各组件分发（见 LICENSING.md §3）。
ALLOWED_IDS = {
    "MIT",
    "Unlicense",
    "Apache-2.0",
    "BSD-3-Clause",
    "CC0-1.0",
    "MIT-0",
    "RPSL-1.0",
    "RCSL-1.0",
    "LicenseRef-Espressif-Modified-MIT",
    "LicenseRef-Unknown",
}

# 许可正文/说明文件：不要求"文件头或 annotation"，也不参与统计。
LICENSE_TEXT_RE = re.compile(
    r"^(LICEN[SC]E|COPYING)([._-].*)?$|.*[-_.]LICEN[SC]E(\.[^.]+)?$",
    re.IGNORECASE,
)

HEADER_SCAN_LINES = 30
SPDX_LICENSE_RE = re.compile(r"SPDX-License-Identifier:\s*(.+?)\s*(?:\*/|-->)?\s*$")
SPDX_COPYRIGHT_RE = re.compile(r"SPDX-FileCopyrightText:\s*(.+?)\s*(?:\*/|-->)?\s*$")
EXPR_SPLIT_RE = re.compile(r"\s+(?:OR|AND)\s+", re.IGNORECASE)


def norm_expr(expr: str) -> str:
    """规范化 SPDX 表达式：收紧空白、统一 OR/AND 大写。"""
    expr = re.sub(r"\s+", " ", expr.strip())
    expr = re.sub(r"\s+(or|and)\s+", lambda m: " " + m.group(1).upper() + " ", expr)
    return expr


def expr_atoms(expr: str) -> list[str]:
    """把表达式拆成标识符（去掉括号与 OR/AND），用于合法性检查。"""
    cleaned = expr.replace("(", " ").replace(")", " ")
    cleaned = EXPR_SPLIT_RE.sub(" ", cleaned)
    return [t for t in re.split(r"\s+", cleaned) if t]


def glob_to_regex(pattern: str) -> re.Pattern[str]:
    out: list[str] = ["^"]
    i = 0
    n = len(pattern)
    while i < n:
        c = pattern[i]
        if c == "*":
            if i + 1 < n and pattern[i + 1] == "*":
                if i + 2 < n and pattern[i + 2] == "/":
                    out.append("(?:.*/)?")
                    i += 3
                else:
                    out.append(".*")
                    i += 2
            else:
                out.append("[^/]*")
                i += 1
        elif c == "?":
            out.append("[^/]")
            i += 1
        elif c == "[":
            j = i + 1
            while j < n and pattern[j] != "]":
                j += 1
            if j < n:
                out.append(pattern[i : j + 1])
                i = j + 1
            else:
                out.append(re.escape(c))
                i += 1
        else:
            out.append(re.escape(c))
            i += 1
    out.append("$")
    return re.compile("".join(out))


@dataclass
class Annotation:
    paths: list[str]
    licenses: list[str]
    copyrights: list[str]
    precedence: str
    index: int
    hit: int = 0
    _compiled: list[re.Pattern[str]] = field(default_factory=list, init=False, repr=False)

    def __post_init__(self) -> None:
        self._compiled = [glob_to_regex(p) for p in self.paths]

    def matches(self, rel: str) -> list[str]:
        """返回命中的模式（可能多条）。"""
        return [p for p, rx in zip(self.paths, self._compiled) if rx.match(rel)]


@dataclass
class FileVerdict:
    path: str
    header_license: str | None
    header_copyrights: list[str]
    toml_license: str | None
    toml_copyrights: list[str]
    toml_patterns: list[str]
    errors: list[str] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)

    @property
    def license(self) -> str | None:
        return self.header_license or self.toml_license


def load_reuse_toml(root: Path) -> list[Annotation]:
    path = root / "REUSE.toml"
    if not path.is_file():
        raise RuntimeError("找不到 REUSE.toml")
    with path.open("rb") as fh:
        data = tomllib.load(fh)
    if data.get("version") != 1:
        raise RuntimeError(f"REUSE.toml version 必须是 1，实际 {data.get('version')!r}")
    annotations: list[Annotation] = []
    for idx, item in enumerate(data.get("annotations", [])):
        paths = item.get("path")
        if isinstance(paths, str):
            paths = [paths]
        if not paths:
            raise RuntimeError(f"REUSE.toml 第 {idx + 1} 条 annotation 缺少 path")
        licenses = item.get("SPDX-License-Identifier")
        if isinstance(licenses, str):
            licenses = [licenses]
        if not licenses:
            raise RuntimeError(f"REUSE.toml {paths[0]} 缺少 SPDX-License-Identifier")
        copyrights = item.get("SPDX-FileCopyrightText")
        if isinstance(copyrights, str):
            copyrights = [copyrights]
        annotations.append(
            Annotation(
                paths=list(paths),
                licenses=[norm_expr(x) for x in licenses],
                copyrights=list(copyrights or []),
                precedence=item.get("precedence", "closest"),
                index=idx,
            )
        )
    return annotations


def git_files(root: Path) -> list[str]:
    proc = subprocess.run(
        [
            "git",
            "-C",
            str(root),
            "ls-files",
            "--cached",
            "--others",
            "--exclude-standard",
            "-z",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            "git ls-files 失败（是否在 git 仓库里？）：" + proc.stderr.decode("utf-8", "replace")
        )
    return sorted(p for p in proc.stdout.decode("utf-8", "replace").split("\0") if p)


def read_header(path: Path) -> tuple[str | None, list[str], list[str]]:
    """返回 (许可表达式, 版权行, 错误)。二进制文件返回 (None, [], [])。"""
    try:
        raw = path.read_bytes()[:8192]
    except OSError as exc:
        return None, [], [f"读取失败: {exc}"]
    if b"\0" in raw:
        return None, [], []
    text = raw.decode("utf-8", "replace")
    licenses: list[str] = []
    copyrights: list[str] = []
    errors: list[str] = []
    for line in text.splitlines()[:HEADER_SCAN_LINES]:
        m = SPDX_LICENSE_RE.search(line)
        if m:
            licenses.append(norm_expr(m.group(1)))
        m = SPDX_COPYRIGHT_RE.search(line)
        if m:
            copyrights.append(m.group(1).strip())
    if len(set(licenses)) > 1:
        errors.append("文件头有多条内容不同的 SPDX-License-Identifier")
    return (licenses[0] if licenses else None), copyrights, errors


def is_license_text(rel: str) -> bool:
    if rel.startswith("LICENSES/"):
        return True
    return bool(LICENSE_TEXT_RE.match(rel.rsplit("/", 1)[-1]))


def main(argv: Iterable[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="检查 MIT + Unlicense 混合许可配置")
    parser.add_argument("--root", default=None, help="仓库根目录（默认：脚本上两级）")
    parser.add_argument("--json", action="store_true", help="输出 JSON")
    parser.add_argument("--verbose", action="store_true", help="列出每个文件的判定")
    args = parser.parse_args(list(argv) if argv is not None else None)

    # Windows 下管道输出默认用 GBK，中文/符号会乱码；管道场景统一成 UTF-8。
    for stream in (sys.stdout, sys.stderr):
        try:
            if hasattr(stream, "reconfigure") and not stream.isatty():
                stream.reconfigure(encoding="utf-8", errors="replace")
        except Exception:
            pass

    root = Path(args.root).resolve() if args.root else Path(__file__).resolve().parents[2]
    if tomllib is None:
        print("需要 Python 3.11+（tomllib）", file=sys.stderr)
        return 2
    try:
        annotations = load_reuse_toml(root)
        files = git_files(root)
    except RuntimeError as exc:
        print(f"[FATAL] {exc}", file=sys.stderr)
        return 2

    errors: list[str] = []
    warnings: list[str] = []
    verdicts: list[FileVerdict] = []
    license_counts: dict[str, int] = {}
    skipped: list[str] = []

    for rel in files:
        if is_license_text(rel):
            skipped.append(rel)
            continue

        header_lic, header_copy, header_errors = read_header(root / rel)

        # 找命中模式；最长模式优先；同长度不同许可 = 矛盾
        hits: list[tuple[int, str, Annotation]] = []
        for ann in annotations:
            for pat in ann.matches(rel):
                hits.append((len(pat), pat, ann))
                ann.hit += 1
        best: list[tuple[int, str, Annotation]] = []
        if hits:
            max_len = max(h[0] for h in hits)
            best = [h for h in hits if h[0] == max_len]
        best_anns = {id(h[2]) for h in best}
        toml_lic: str | None = None
        toml_copy: list[str] = []
        toml_pats: list[str] = []
        if best_anns:
            ann = best[0][2]
            toml_lic = " AND ".join(ann.licenses) if len(ann.licenses) > 1 else ann.licenses[0]
            toml_copy = ann.copyrights
            toml_pats = [h[1] for h in best]
            if len(best_anns) > 1:
                others = {id(h[2]) for h in best}
                lic_sets = {tuple(a.licenses) for a in annotations if id(a) in others}
                if len(lic_sets) > 1:
                    errors.append(
                        f"{rel}: 多条同长度路径模式给出不同许可 {sorted(lic_sets)}"
                    )

        v = FileVerdict(
            path=rel,
            header_license=header_lic,
            header_copyrights=header_copy,
            toml_license=toml_lic,
            toml_copyrights=toml_copy,
            toml_patterns=toml_pats,
            errors=list(header_errors),
        )

        for msg in v.errors:
            errors.append(f"{rel}: {msg}")

        if header_lic is None and toml_lic is None:
            errors.append(f"{rel}: 未标注许可（没有 SPDX 头，也没有命中 REUSE.toml）")
        elif header_lic is not None and toml_lic is not None:
            header_norm = norm_expr(header_lic)
            toml_norm = norm_expr(toml_lic)
            if header_norm != toml_norm:
                errors.append(
                    f"{rel}: 文件头许可 {header_norm!r} 与 REUSE.toml {toml_norm!r} 矛盾"
                )
        elif header_lic is not None and not header_copy:
            v.warnings.append("Unlicense/SPDX 头缺少 SPDX-FileCopyrightText")
            warnings.append(f"{rel}: 文件头缺少 SPDX-FileCopyrightText")

        # 标识合法性
        for expr in {x for x in (header_lic, toml_lic) if x}:
            for atom in expr_atoms(expr):
                if atom not in ALLOWED_IDS:
                    errors.append(f"{rel}: 未允许的 SPDX 标识 {atom!r}（见 ALLOWED_IDS）")

        if v.license:
            license_counts[v.license] = license_counts.get(v.license, 0) + 1
        verdicts.append(v)

    # 陈旧的 annotation 模式
    for ann in annotations:
        if ann.hit == 0:
            warnings.append(f"REUSE.toml 路径模式未命中任何文件: {ann.paths}")

    # 许可正文存在性
    for name in ("MIT.txt", "Unlicense.txt"):
        if not (root / "LICENSES" / name).is_file():
            errors.append(f"缺少 LICENSES/{name}")

    payload = {
        "ok": not errors,
        "root": str(root),
        "summary": {
            "scanned": len(files),
            "checked": len(verdicts),
            "skipped_license_texts": len(skipped),
            "licenses": dict(sorted(license_counts.items())),
            "errors": len(errors),
            "warnings": len(warnings),
        },
        "errors": errors,
        "warnings": warnings,
        "files": [
            {
                "path": v.path,
                "license": v.license,
                "header": v.header_license,
                "toml": v.toml_license,
                "toml_patterns": v.toml_patterns,
            }
            for v in verdicts
        ]
        if args.verbose or args.json
        else [],
    }

    if args.json:
        print(json.dumps(payload, ensure_ascii=False, indent=2))
        return 0 if payload["ok"] else 1

    print("许可证检查：MIT + Unlicense 混合许可")
    print(f"仓库根目录: {root}")
    print(f"扫描文件: {payload['summary']['scanned']}（跳过许可正文 {len(skipped)}）")
    for lic, cnt in sorted(license_counts.items()):
        print(f"  {lic:<28} {cnt:>5} 个文件")
    if args.verbose:
        for v in verdicts:
            print(f"  [{'H' if v.header_license else ' '}{'T' if v.toml_license else ' '}] "
                  f"{v.license or '??':<28} {v.path}")
    if warnings:
        print(f"\n警告 {len(warnings)} 条：")
        for w in warnings:
            print("  [!] " + w)
    if errors:
        print(f"\n错误 {len(errors)} 条：")
        for e in errors:
            print("  [x] " + e)
        print("\n结果：失败")
        return 1
    print("\n结果：通过（没有未标注、没有矛盾配置）")
    return 0


if __name__ == "__main__":
    sys.exit(main())

