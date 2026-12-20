# -*- coding: utf-8 -*-
"""按固件 lyrics.c 的边界检查提取出的 .lrc（UTF-8 / 256KB / 8192 条 / 单行 512 字符）。

用法：
    python tests/check_lrc.py <输出目录>     # 递归检查目录下所有 .lrc
"""
import os
import re
import sys

if len(sys.argv) < 2:
    print("usage: check_lrc.py <生成的 .lrc 目录>")
    sys.exit(2)

ROOT = sys.argv[1]

TAG = re.compile(r"\[\d{1,3}:\d{1,2}(?:[.:]\d{1,3})?\]")

total = 0
problems = 0
for dirpath, _, names in os.walk(ROOT):
    for name in names:
        if not name.lower().endswith(".lrc"):
            continue
        path = os.path.join(dirpath, name)
        total += 1
        raw = open(path, "rb").read()
        try:
            text = raw.decode("utf-8")
        except UnicodeDecodeError as exc:
            print("BAD UTF8", path, exc)
            problems += 1
            continue
        if raw.startswith(b"\xef\xbb\xbf"):
            print("BOM", path)
            problems += 1
        if b"\x00" in raw:
            print("NUL", path)
            problems += 1
        if len(raw) > 256 * 1024:
            print("TOO LARGE", path, len(raw))
            problems += 1

        entries = 0
        max_chars = 0
        untagged = 0
        for line in text.split("\n"):
            if not line:
                continue
            matches = TAG.findall(line)
            if matches:
                entries += len(matches)
                body = TAG.sub("", line)
                max_chars = max(max_chars, len(body))
            elif not line.startswith("["):
                untagged += 1
        if entries > 8192:
            print("TOO MANY ENTRIES", path, entries)
            problems += 1
        if max_chars > 512:
            print("LINE TOO LONG", path, max_chars)
            problems += 1
        if entries == 0:
            print("NO TAGS", path)
            problems += 1

print("checked {0} lrc, problems={1}".format(total, problems))
