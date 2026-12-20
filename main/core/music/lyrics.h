// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-FileCopyrightText: 2026 sAkura-IO
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file lyrics.h
 * @brief 歌词解析与"当前歌曲歌词"管理
 *
 * 查找顺序（歌曲 /sdcard/musics/夜曲.mp3）：
 *   1. **音频文件内置歌词**（ID3v2 USLT/ULT、SYLT/SLT、TXXX；FLAC/OGG 的
 *      Vorbis comment；M4A 的 ©lyr）—— 由 embedded_lyrics.c 提取并归一化成
 *      UTF-8 LRC 文本，再走下面同一套解析；
 *   2. 歌曲同目录同名歌词：/sdcard/musics/夜曲.lrc；
 *   3. 元数据目录下的歌词：/sdcard/.ecov/musics/夜曲.lrc。
 *
 * 内置歌词优先，但**解析不出时间标签时会自动回退**到 .lrc 文件（纯文本
 * USLT 很常见，不能因此把已有的 .lrc 顶掉）。
 *
 * 解析结果不复制歌词文本：整份歌词（`.lrc` 文件，或内置标签提取出的文本池）
 * 读入 PSRAM 后**原地**按行切分，
 * lyrics_line_t 只保存相对文本池的字节偏移与长度。单行歌词的第二行长度
 * 为 0；双行歌词（同时间戳的两条，或单条中间带" / "的歌词+翻译）的
 * 第二行指向文本池中斜杠后的位置。
 *
 * 处理边界（与产品约定一致）：
 *   - 只接受 UTF-8（可带 BOM），非 UTF-8 / 含 NUL 的文件直接拒绝；
 *   - 文件大小 ≤ 256KB；
 *   - 条目数 ≤ 8192（合并前的时间标签条目；超过则拒绝，避免半份歌词）；
 *   - 单行 ≤ 512 个 UTF-8 字符（超长行截断并计数，不放弃整份歌词）；
 *   - 时间标签支持 1~3 位分钟、0~2 位秒、1~3 位小数（两位按厘秒、三位
 *     按毫秒；`[00:01]` 视为 0 ms），并支持标准 `[offset:±N]` 毫秒偏移。
 *
 * 内存：lines（16B × 条目数，最坏 128KB）+ 文本池（≤256KB）全部在 PSRAM，
 * 由 lyrics_free() 统一释放。
 */

/* 硬上限（超限文件拒绝/截断，见文件头说明） */
#define LYRICS_MAX_FILE_BYTES   (256 * 1024)   /* .lrc 文件最大 256KB */
#define LYRICS_MAX_ENTRIES      8192           /* 最多 8192 个条目 */
#define LYRICS_LINE_MAX_CHARS   512            /* 单行最多 512 个 UTF-8 字符 */
#define LYRICS_LINE_MAX_BYTES   2048           /* 512 字符 × UTF-8 最长 4 字节 */

/**
 * @brief 一条歌词（16 字节；8192 条 = 128KB PSRAM）
 *
 * 字段顺序刻意把两个 u32 偏移放前面、两个 u16 长度放后面：这样结构体
 * 正好 16 字节。若按"time/off1/len1/off2/len2"排列，off_line2 的 4 字节
 * 对齐会在中间插入 2 字节 padding，变成 20 字节（8192 条多占 32KB）。
 *
 * 文本不拷贝进结构体：off_line1/off_line2 是相对 lyrics_t.text 的字节偏移，
 * len 是字节长度（不含 '\0'；文本池内每行都已原地插入终止符）。
 * len_line2 == 0 表示单行歌词；此时 off_line2 无意义。
 */
typedef struct {
    uint32_t time;        /* 起始时间（毫秒，已应用 [offset:] 并钳到 >= 0） */
    uint32_t off_line1;   /* 第一行在 text 池中的字节偏移 */
    uint32_t off_line2;   /* 第二行在 text 池中的字节偏移 */
    uint16_t len_line1;   /* 第一行字节长度（0 = 空行，用于间奏清屏） */
    uint16_t len_line2;   /* 第二行字节长度（0 = 单行） */
} lyrics_line_t;

/** 解析统计（诊断/串口打印用，不参与歌词显示） */
typedef struct {
    uint32_t raw_entries;      /* 合并前的时间标签条目数（多标签行按标签数计） */
    uint32_t merged_pairs;     /* 同时间戳合并成双行的次数 */
    uint32_t dropped_entries;  /* 合并时丢弃的重复空行/第三行 */
    uint32_t same_line_pairs;  /* 双行两行内容完全相同、被压成单行的次数 */
    uint32_t truncated_lines;  /* 超长被截断的行数 */
    uint32_t multi_tag_lines;  /* 一行含多个时间标签的行数 */
    uint32_t ms2_tags;         /* 两位小数（厘秒）标签数 */
    uint32_t ms3_tags;         /* 三位小数（毫秒）标签数 */
    uint32_t max_line_bytes;   /* 原始最长单行字节数 */
    uint32_t max_line_chars;   /* 原始最长单行字符数 */
    uint32_t read_us;          /* 读文件耗时（us） */
    uint32_t parse_us;         /* 解析总耗时（含 UTF-8 校验/排序/合并，us） */
    uint32_t sort_us;          /* 乱序排序耗时（源文件已有序时为 0，us） */
    uint32_t merge_us;         /* 双行合并耗时（us） */
} lyrics_stats_t;

/** 解析后的歌词（lines/text 均为 PSRAM，用 lyrics_free 释放） */
typedef struct {
    lyrics_line_t *lines;  /* 条目数组（按 time 升序） */
    uint32_t count;        /* 条目数 */
    uint32_t capacity;     /* lines 数组容量（内部用，调用方可忽略） */
    char *text;            /* UTF-8 文本池（.lrc 原文，原地切分） */
    uint32_t text_size;    /* 文本池有效字节数（去掉 BOM 后） */
    int32_t offset_ms;     /* [offset:] 标签值（毫秒，已应用到所有 time） */
    uint16_t flags;        /* LYRICS_FLAG_* */
    uint16_t reserved;
    char path[320];        /* 实际加载的 .lrc 路径（空串 = 未加载） */
    lyrics_stats_t stats;
} lyrics_t;

enum {
    LYRICS_FLAG_BOM      = 1 << 0,  /* 文件带 UTF-8 BOM（已去掉） */
    LYRICS_FLAG_CRLF     = 1 << 1,  /* 文件含 CRLF 行尾 */
    LYRICS_FLAG_REORDER  = 1 << 2,  /* 源文件时间戳乱序，已稳定排序 */
    LYRICS_FLAG_TRUNC    = 1 << 3,  /* 有超长行被截断 */
    LYRICS_FLAG_EMBEDDED = 1 << 4,  /* 文本来自音频文件内置标签（不是 .lrc） */
};

/**
 * @brief 当前歌曲歌词的加载状态（设置页「歌词」格显示用）
 *
 * 与"开关是否打开"是两件事：开关关闭时设置页直接显示「歌词关闭」，
 * 不读本状态；开关打开时才按本状态显示「歌词开启 / 无歌词 / 无效歌词」。
 */
typedef enum {
    LYRICS_STATE_NONE = 0,  /* 尚未加载（无歌曲/加载中） */
    LYRICS_STATE_OK,        /* 已加载可用歌词（count > 0） */
    LYRICS_STATE_NO_FILE,   /* 内置标签里没有歌词，同目录/.ecov 也没有 .lrc */
    LYRICS_STATE_INVALID,   /* 找到了歌词，但为空/编码非法/超限/无时间标签 */
} lyrics_state_t;

/**
 * @brief 构造歌曲同目录的同名 .lrc 路径
 *
 * "/sdcard/musics/夜曲.mp3" → "/sdcard/musics/夜曲.lrc"
 *
 * @return 写入字符数（不含 '\0'）；参数非法/缓冲不足返回 0
 */
size_t lyrics_build_local_path(const char *song_path, char *buf, size_t buf_size);

/**
 * @brief 构造 .ecov 下与歌曲相对路径对应的 .lrc 路径
 *
 * "/sdcard/musics/夜曲.mp3" → "/sdcard/.ecov/musics/夜曲.lrc"
 *
 * @return 写入字符数（不含 '\0'）；路径不以 /sdcard/ 开头/缓冲不足返回 0
 */
size_t lyrics_build_ecov_path(const char *song_path, char *buf, size_t buf_size);

/**
 * @brief 读取并解析一首歌的歌词（不保留全局状态）
 *
 * 依次尝试：音频文件内置歌词（embedded_lyrics.c）→ 同目录 `.lrc` → `.ecov`
 * 下的 `.lrc`。内置歌词解析不出时间标签时自动回退到文件，所以纯文本 USLT
 * 不会顶掉已有 `.lrc`。成功时 out 内所有指针由本模块分配（PSRAM），调用方用
 * lyrics_free() 释放；失败时 out 已清零。
 *
 * @param song_path 歌曲完整路径（"/sdcard/..."）
 * @param out       输出（调用方栈/静态结构均可）
 * @return ESP_OK；ESP_ERR_NOT_FOUND（内置与两处 .lrc 都没有可用歌词）；
 *         ESP_ERR_INVALID_SIZE（文件为空/>256KB/条目>8192）；
 *         ESP_ERR_INVALID_RESPONSE（非 UTF-8/读取不完整）；ESP_ERR_NO_MEM
 */
esp_err_t lyrics_load(const char *song_path, lyrics_t *out);

/** @brief 释放 lyrics_load 分配的 PSRAM（安全；lyr 可为 NULL） */
void lyrics_free(lyrics_t *lyr);

/**
 * @brief 初始化歌词模块（内部互斥量 + 调试用串口轮询任务）
 *
 * 由 player_controller_init 在播放器就绪后调用。CONFIG_LYRICS_SERIAL_LIVE
 * 打开时创建一个**普通 100ms 轮询任务**，读 mp3_player 的毫秒位置并调
 * lyrics_tick() 打印当前行（仅调试用，不是歌词系统的核心机制）。
 * 关闭时只创建互斥量，歌词数据照常可被播放页拉取。
 *
 * 未来播放页接入后，由 UI 自己的 timer 调 lyrics_tick()/lyrics_find_at()，
 * 不需要这个调试任务。
 *
 * 可重复调用（已初始化时直接返回 ESP_OK）。
 *
 * @return ESP_OK；ESP_ERR_NO_MEM（互斥量/任务创建失败，歌词解析仍可用）
 */
esp_err_t lyrics_init(void);

/** @brief 停止调试打印任务并释放当前歌词（player_controller_deinit 调用） */
void lyrics_deinit(void);

/**
 * @brief 加载并替换"当前歌曲歌词"单例
 *
 * 切歌时由播放控制器任务调用。成功后重置实时打印的"上一条索引"，下一次
 * 打印任务 tick 会从当前播放位置对应的歌词行开始；失败（包括没有歌词）
 * 也会释放上一首的歌词，避免继续打印旧内容。
 *
 * ⚠ 线程约定：控制器任务调用本函数；打印任务通过内部互斥量访问单例，
 *   两者不会看到已释放的歌词。lyrics_get_current 仍是无锁只读快照，
 *   仅供同一任务上下文/调试用，播放页接入时需要改成引用计数（见
 *   ideas_and_exps/LYRICS.md）。
 *
 * @param song_path 歌曲完整路径
 * @return ESP_OK；错误码同 lyrics_load
 */
esp_err_t lyrics_load_current(const char *song_path);

/** @brief 当前歌曲歌词（未加载/已释放时为 NULL；只读） */
const lyrics_t *lyrics_get_current(void);

/**
 * @brief 当前歌曲歌词的加载状态（线程安全；可在任意任务调用）
 *
 * 每次 lyrics_load_current()/lyrics_unload() 更新。UI 的设置页用它在
 * 「歌词开启 / 无歌词 / 无效歌词」之间切换文字。
 */
lyrics_state_t lyrics_get_state(void);

/**
 * @brief 锁定当前歌词数据（播放页 UI 读取用），返回数据代次
 *
 * 切歌时 lyrics_load_current() 会先持本锁把 s_current 摘掉再读 SD，因此
 * **必须在锁内**读取歌词指针/条目文本，否则可能与释放竞争。典型用法：
 *
 *     uint32_t gen = lyrics_view_lock();
 *     const lyrics_t *lyr = lyrics_get_current();
 *     if (lyr != NULL) { idx = lyrics_find_at(lyr, pos_ms); ...复制文本... }
 *     lyrics_view_unlock();
 *
 * 返回值为数据代次（每次挂上/摘掉歌词都变化，用于判断是否需要刷新 UI）；
 * 0 表示锁尚未初始化（lyrics_init 之前），此时仍可安全调用 unlock。
 *
 * ⚠ 锁内不要读 SD/写日志/长时间操作：歌词加载流程会等这把锁。
 */
uint32_t lyrics_view_lock(void);

/** @brief 解锁当前歌词数据（必须与 lyrics_view_lock 配对） */
void lyrics_view_unlock(void);

/**
 * @brief 给定播放位置，找当前应显示的歌词条目（二分查找）
 *
 * 返回最后一个 `time <= pos_ms` 的条目下标；pos_ms 在第一条之前返回 -1。
 * 这是播放页接入时读歌词的入口（不依赖串口打印开关）：
 *   idx = lyrics_find_at(lyr, pos_ms);
 *   len1/line1、len2/line2 取自 lyr->lines[idx] 的偏移与长度。
 *
 * ⚠ 调用方需保证 lyr 在调用期间有效（当前 lyrics_get_current 是无锁快照，
 *   播放页接入时要配合引用计数/双缓冲，见 ideas_and_exps/LYRICS.md §7）。
 */
int32_t lyrics_find_at(const lyrics_t *lyr, uint32_t pos_ms);

/**
 * @brief 拉取式更新：给定播放位置，返回当前歌词条目索引
 *
 * 歌词系统的核心接口（**不主动通知**）：串口调试任务现在每 100ms 调用它；
 * 未来播放页由 UI 自己的 timer 调用它拿索引，再读 `lyr->lines[idx]` 的
 * 偏移/长度更新 label。调试开关打开时索引变化会打印到串口。
 *
 * 性能：内部缓存"当前条目 + 上次拉取位置"。pos_ms 仍落在当前条目的
 * `[lines[idx].time, lines[idx+1].time)` 区间内时直接返回缓存索引（不二分）；
 * 换行、seek、回退等超出区间时才重新二分查找。
 *
 * @param pos_ms 当前播放位置（毫秒）
 * @return 当前条目下标；-1 = 还没到第一条 / 无歌词
 */
int32_t lyrics_tick(uint32_t pos_ms);

/** @brief 释放当前歌曲歌词（关机/控制器反初始化时调用，可重复） */
void lyrics_unload(void);

/**
 * @brief 把整份歌词一次性打印到串口（手动调试用，正常运行不调用）
 *
 * 正常播放走 lyrics_init 创建的实时打印任务；本函数仅用于验证解析结果。
 * ⚠ 115200 波特下大歌词会阻塞数秒（ESP_LOG 同步写 UART）。
 */

#ifdef __cplusplus
}
#endif
