// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file embedded_lyrics.h
 * @brief 从音频文件**内置标签**里取歌词，归一化成固件可解析的 UTF-8 LRC 文本
 *
 * 支持的容器 / 标签（与 PC 端 `related_project/MP3InfoScanner2` 的提取规则一致）：
 *
 * | 容器 | 标签 | 说明 |
 * |---|---|---|
 * | MP3 / WAV(ID3 chunk) | ID3v2.3/2.4 `USLT`、v2.2 `ULT` | 非同步歌词，常见做法是把整份 LRC 存进来 |
 * | 同上 | ID3v2.3/2.4 `SYLT`、v2.2 `SLT` | 同步歌词（时间戳=毫秒），逐条转 `[mm:ss.cc]` |
 * | 同上 | ID3v2 `TXXX`（LYRICS / LYRIC / UNSYNCEDLYRICS / SYNCEDLYRICS…） | 自定义帧兜底 |
 * | FLAC / OGG Vorbis | Vorbis comment `LYRICS` / `UNSYNCEDLYRICS` / `SYNCEDLYRICS` / `LYRIC` | |
 * | M4A | `moov/udta/meta/ilst/©lyr` | UTF-8 原文 |
 *
 * 多条歌词帧的取舍与 PC 工具相同：**带时间标签 > 中文（chi/zho/cmn/zh）> 帧顺序**。
 * 一条都没命中时返回 ESP_ERR_NOT_FOUND；命中了但正文没有时间标签也会照常返回，
 * 由 lyrics.c 的解析器判定为"无可显示歌词"并回退 `.lrc`。
 *
 * ID3 文本编码统一转 UTF-8：0=ISO-8859-1、1=UTF-16(BOM)、2=UTF-16BE、3=UTF-8。
 * 原文里的 BOM / NUL 填充 / CRLF 全部归一化，末尾补一个 '\n'；超过
 * 256KB（与 lyrics.h 的 LYRICS_MAX_FILE_BYTES 一致）时在最后一个换行处截断。
 *
 * ⚠ 内存：结果缓冲在 PSRAM（256KB 上限），单个标签块最多读取 1MB；所有中间
 *   缓冲用完即释放，不常驻。调用点在播放控制器任务（切歌）里，不要在 LVGL
 *   任务里调用（会阻塞几十 ms 读 SD）。
 *
 * ⚠ 与 cover_art.c 的关系：封面与歌词各自解析容器（ID3/FLAC/OGG/WAV/MP4），
 *   这里**刻意不复用** cover_art 的内部函数——那套实现只认 JPEG，改成通用会
 *   牵动封面路径（而封面没有自动化测试）。两条路径互不影响。
 */

/**
 * @brief 取一首歌的内置歌词（UTF-8 LRC 文本，已归一化）
 *
 * @param song_path   歌曲完整路径（按扩展名分派：.mp3/.flac/.ogg/.oga/.wav/.m4a）
 * @param text_out    成功时返回新分配的文本缓冲（**以 '\0' 结尾**，PSRAM 优先），
 *                    用完用 free() 释放（lyrics_t 的 text 池由 lyrics_free 统一释放）
 * @param size_out    返回有效字节数（不含结尾 '\0'）
 * @param source_out  可选，返回命中的来源（如 "USLT:chi"、"SYLT"、"VORBIS:LYRICS"、
 *                    "TXXX:LYRICS"、"MP4:lyr"），仅用于日志；可为 NULL
 * @param source_size source_out 缓冲长度（建议 ≥ 32）
 * @return ESP_OK 成功；ESP_ERR_NOT_FOUND 标签里没有歌词；
 *         ESP_ERR_INVALID_SIZE 标签块超过上限；ESP_ERR_NO_MEM 内存不足；
 *         其它为文件读取/解析错误
 */
esp_err_t embedded_lyrics_find(const char *song_path, char **text_out,
                               size_t *size_out, char *source_out,
                               size_t source_size);

#ifdef __cplusplus
}
#endif
