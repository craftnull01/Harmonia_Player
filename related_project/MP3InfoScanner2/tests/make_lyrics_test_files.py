# -*- coding: utf-8 -*-
"""生成带内嵌歌词的合成测试文件（仅标签，不含音频），用于验证扫描器提取逻辑。

用法：
    python tests/make_lyrics_test_files.py
    # 产物在 tests/lib/，随后用扫描器 / ScannerHarness 的「只提取歌词」模式扫描：
    #   ScannerHarness.exe tests/lib <输出目录> lyrics
    # 结果用 tests/check_lrc.py <输出目录> 按固件边界校验。

覆盖：USLT（UTF-8/UTF-16）、SYLT（乱序毫秒时间戳）、TXXX:LYRICS、
FLAC VORBIS_COMMENT、M4A ©lyr，以及一个应被跳过的纯文本 USLT。
"""
import os

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "lib")
os.makedirs(ROOT, exist_ok=True)

LRC = "\n".join([
    "[ti:测试歌曲]",
    "[ar:测试歌手]",
    "[00:01.00]第一行歌词",
    "[00:05.50]第二行歌词",
    "[00:10.25]第三行歌词",
])


def syncsafe(n):
    return bytes([(n >> 21) & 0x7F, (n >> 14) & 0x7F, (n >> 7) & 0x7F, n & 0x7F])


def id3_frame(fid, payload):
    return fid.encode("ascii") + len(payload).to_bytes(4, "big") + b"\x00\x00" + payload


def id3_tag(frames):
    body = b"".join(frames)
    return b"ID3\x03\x00\x00" + syncsafe(len(body)) + body


def uslt(payload_text, encoding=3):
    if encoding == 3:
        body = payload_text.encode("utf-8")
        return b"\x03chi\x00" + body
    # UTF-16（带 BOM），描述字段为空：BOM + 终止符
    body = b"\xff\xfe" + payload_text.encode("utf-16-le")
    return b"\x01chi\xff\xfe\x00\x00" + body


def sylt(entries):
    payload = b"\x03chi" + bytes([2, 1]) + b"\x00"
    for text, ms in entries:
        payload += text.encode("utf-8") + b"\x00" + ms.to_bytes(4, "big")
    payload += b"\x00" + (0).to_bytes(4, "big")
    return payload


def txxx(key, value):
    return b"\x03" + key.encode("ascii") + b"\x00" + value.encode("utf-8")


def write(name, data):
    path = os.path.join(ROOT, name)
    with open(path, "wb") as fh:
        fh.write(data)
    print("wrote", path, len(data), "bytes")


def mp3(name, frames):
    write(name, id3_tag(frames))


def title(text):
    return id3_frame("TIT2", b"\x03" + text.encode("utf-8"))


# 1) USLT 里直接存整份 LRC
mp3("01_uslt_lrc.mp3", [
    title("USLT 带时间标签"),
    id3_frame("USLT", uslt(LRC)),
])

# 2) USLT 纯文本（没有时间标签）→ 应跳过并警告
mp3("02_uslt_plain.mp3", [
    title("USLT 纯文本"),
    id3_frame("USLT", uslt("这是没有时间标签的歌词\n第二行\n第三行")),
])

# 3) SYLT 毫秒时间戳 → 转 LRC
mp3("03_sylt.mp3", [
    title("SYLT 同步歌词"),
    id3_frame("SYLT", sylt([
        ("SYLT 第三句", 9000),
        ("SYLT 第一句", 1500),
        ("SYLT 第二句", 4200),
    ])),
])

# 4) TXXX:LYRICS
mp3("04_txxx.mp3", [
    title("TXXX 歌词"),
    id3_frame("TXXX", txxx("LYRICS", LRC)),
])

# 5) UTF-16 USLT
mp3("05_uslt_utf16.mp3", [
    title("USLT UTF-16"),
    id3_frame("USLT", uslt(LRC, encoding=1)),
])


def vorbis_comment(entries):
    vendor = b"synthetic-test"
    payload = len(vendor).to_bytes(4, "little") + vendor
    payload += len(entries).to_bytes(4, "little")
    for key, value in entries:
        item = (key + "=" + value).encode("utf-8")
        payload += len(item).to_bytes(4, "little") + item
    return payload


# 6) FLAC：只有 VORBIS_COMMENT 元数据块（没有 STREAMINFO，扫描器不要求）
comment = vorbis_comment([("TITLE", "FLAC 歌词"), ("LYRICS", LRC)])
flac = b"fLaC" + bytes([0x80 | 4]) + len(comment).to_bytes(3, "big") + comment
write("06_flac_lyrics.flac", flac)


def atom(name, payload):
    return (8 + len(payload)).to_bytes(4, "big") + name + payload


# 7) M4A：moov/udta/meta/ilst/©lyr
def mp4_lyrics(text):
    data = atom(b"data", (1).to_bytes(4, "big") + (0).to_bytes(4, "big") + text.encode("utf-8"))
    item = atom(b"\xa9lyr", data)
    ilst = atom(b"ilst", item)
    meta = atom(b"meta", b"\x00\x00\x00\x00" + ilst)
    udta = atom(b"udta", meta)
    return atom(b"moov", udta)


write("07_m4a_lyrics.m4a", mp4_lyrics(LRC))
print("done")

