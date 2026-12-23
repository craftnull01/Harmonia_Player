// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-FileCopyrightText: 2026 sAkura-IO
// SPDX-License-Identifier: Unlicense

#include "core/music/lyrics.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/hardware/audio/mp3_player.h"
#include "core/music/embedded_lyrics.h"
#include "core/utils/task_psram.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "lyrics";

/* 条目数组初始容量（按需倍增到 LYRICS_MAX_ENTRIES；小歌词只占几 KB） */
#define LYRICS_INIT_CAP         64
/* 一行最多接受多少个连续时间标签（正常 1 个，双语歌词偶见 2 个） */
#define LYRICS_MAX_TAGS_PER_LINE 8
/* 手动全量打印时一次最多打印多少条（防止异常大文件堵几分钟） */
#define LYRICS_DUMP_MAX_LINES   1024

/* 串口调试打印：普通 100ms 轮询任务（不是歌词系统的核心机制）。
   未来播放页由 UI 自己的 timer 调 lyrics_tick() 拉取，不再跑这个任务。 */
#define LYRICS_TICK_MS          100
#define LYRICS_TASK_STACK       4096
#define LYRICS_TASK_PRIO        2
#define LYRICS_TASK_CORE        1

/* 结构体布局是性能设计的一部分：16 字节 × 8192 = 128KB（见 lyrics.h） */
_Static_assert(sizeof(lyrics_line_t) == 16, "lyrics_line_t 必须是 16 字节（字段顺序不要改）");

static lyrics_t *s_current;          /* 当前歌曲歌词 */
static SemaphoreHandle_t s_lock;     /* 保护 s_current / s_last_index 的替换与拉取 */
static TaskHandle_t s_task;          /* 串口调试轮询任务（仅 CONFIG_LYRICS_SERIAL_LIVE） */
static volatile bool s_task_run;     /* 任务退出请求 */
static int32_t s_last_index = -1;    /* 缓存的当前条目（-1=第一条之前/无） */
static uint32_t s_last_pos_ms;       /* 上次拉取时的播放位置（调试/范围判断） */
/* 设置页「歌词」格显示用：当前歌曲的加载结果（锁内读写） */
static lyrics_state_t s_state = LYRICS_STATE_NONE;
/* 数据代次：每次挂上/摘掉 s_current 都 +1。播放页 UI 用它判断"同一首歌
   重新加载"（指针可能被 malloc 复用，不能只比指针）。从 1 起，0 = 锁未初始化 */
static uint32_t s_generation = 1;

/* ------------------------------------------------------------------ */
/* 小工具                                                              */
/* ------------------------------------------------------------------ */

/* UTF-8 字符数（首字节计数；调用前必须已通过 utf8_valid） */
static uint32_t utf8_count(const char *s, size_t n)
{
    uint32_t count = 0;
    for (size_t i = 0; i < n; i++) {
        if (((uint8_t)s[i] & 0xC0) != 0x80) {
            count++;
        }
    }
    return count;
}

/* 返回前 max_chars 个字符的字节长度（不超过 n）。用于按字符截断。 */
static size_t utf8_cut_chars(const char *s, size_t n, uint32_t max_chars)
{
    uint32_t count = 0;
    size_t i = 0;
    while (i < n && count < max_chars) {
        uint8_t c = (uint8_t)s[i];
        size_t step = 1;
        if (c >= 0xF0) {
            step = 4;
        } else if (c >= 0xE0) {
            step = 3;
        } else if (c >= 0xC0) {
            step = 2;
        }
        if (i + step > n) {
            return n;
        }
        i += step;
        count++;
    }
    return i;
}

/* 严格 UTF-8 校验：拒绝 NUL、overlong、代理区、>U+10FFFF。
   bad_off 返回第一个非法字节偏移（可为 NULL）。 */
static bool utf8_valid(const char *text, size_t n, size_t *bad_off)
{
    const uint8_t *s = (const uint8_t *)text;
    size_t i = 0;
    while (i < n) {
        uint8_t c = s[i];
        if (c == 0) {
            if (bad_off) *bad_off = i;
            return false;
        }
        if (c < 0x80) {
            i++;
            continue;
        }
        if ((c & 0xE0) == 0xC0) {
            if (i + 1 >= n || (s[i + 1] & 0xC0) != 0x80) {
                if (bad_off) *bad_off = i;
                return false;
            }
            uint32_t cp = ((uint32_t)(c & 0x1F) << 6) | (s[i + 1] & 0x3F);
            if (cp < 0x80) {   /* overlong */
                if (bad_off) *bad_off = i;
                return false;
            }
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            if (i + 2 >= n || (s[i + 1] & 0xC0) != 0x80 || (s[i + 2] & 0xC0) != 0x80) {
                if (bad_off) *bad_off = i;
                return false;
            }
            uint32_t cp = ((uint32_t)(c & 0x0F) << 12) |
                          ((uint32_t)(s[i + 1] & 0x3F) << 6) |
                          (s[i + 2] & 0x3F);
            if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) {
                if (bad_off) *bad_off = i;
                return false;
            }
            i += 3;
        } else if ((c & 0xF8) == 0xF0) {
            if (i + 3 >= n || (s[i + 1] & 0xC0) != 0x80 ||
                (s[i + 2] & 0xC0) != 0x80 || (s[i + 3] & 0xC0) != 0x80) {
                if (bad_off) *bad_off = i;
                return false;
            }
            uint32_t cp = ((uint32_t)(c & 0x07) << 18) |
                          ((uint32_t)(s[i + 1] & 0x3F) << 12) |
                          ((uint32_t)(s[i + 2] & 0x3F) << 6) |
                          (s[i + 3] & 0x3F);
            if (cp < 0x10000 || cp > 0x10FFFF) {
                if (bad_off) *bad_off = i;
                return false;
            }
            i += 4;
        } else {
            if (bad_off) *bad_off = i;
            return false;
        }
    }
    return true;
}

/* 行是否可视作"空"：空串、全空白，或占位符 "//"（Q:\MP3Player 实例里
   有声书/纯音乐歌词用 `//` 占位）。用于双行合并时避免把 `//` 当翻译。 */
static bool text_is_blank(const char *s, uint16_t len)
{
    uint16_t i = 0;
    while (i < len && (s[i] == ' ' || s[i] == '\t')) {
        i++;
    }
    uint16_t j = len;
    while (j > i && (s[j - 1] == ' ' || s[j - 1] == '\t')) {
        j--;
    }
    if (j == i) {
        return true;
    }
    return (j - i == 2 && s[i] == '/' && s[i + 1] == '/');
}

/* 校验/截断一行到 ≤512 字符、≤2048 字节，并更新统计与 flags */
static void line_fit(char *s, size_t *len, lyrics_stats_t *st, uint16_t *flags)
{
    size_t n = *len;
    uint32_t chars = utf8_count(s, n);

    if ((uint32_t)n > st->max_line_bytes) {
        st->max_line_bytes = (uint32_t)n;
    }
    if (chars > st->max_line_chars) {
        st->max_line_chars = chars;
    }

    if (chars > LYRICS_LINE_MAX_CHARS) {
        size_t cut = utf8_cut_chars(s, n, LYRICS_LINE_MAX_CHARS);
        if (cut < n) {
            s[cut] = '\0';
            n = cut;
            *flags |= LYRICS_FLAG_TRUNC;
            st->truncated_lines++;
        }
    }
    /* 512 字符 × UTF-8 最长 4 字节 = 2048，理论上字符限制已覆盖；这里只做
       防御性兜底，并保证截断点落在 UTF-8 字符边界上。 */
    if (n > LYRICS_LINE_MAX_BYTES) {
        n = LYRICS_LINE_MAX_BYTES;
        while (n > 0 && ((uint8_t)s[n] & 0xC0) == 0x80) {
            n--;
        }
        s[n] = '\0';
        *flags |= LYRICS_FLAG_TRUNC;
        st->truncated_lines++;
    }
    *len = n;
}

/* 把一首歌词按"内容 + 两侧空白"的斜杠拆成两行（双语歌词）。
   只拆第一个符合条件且两侧都非空的斜杠；不拆 "AC/DC" 这类无空格斜杠。 */
static void split_slash(char *text, char **l1, size_t *len1, char **l2, size_t *len2)
{
    *l1 = text;
    *len1 = strlen(text);
    *l2 = NULL;
    *len2 = 0;

    for (char *p = text; *p != '\0'; p++) {
        if (*p != '/') {
            continue;
        }
        char *a = p;
        while (a > text && (a[-1] == ' ' || a[-1] == '\t')) {
            a--;
        }
        if (a == p || a == text) {
            continue;   /* 斜杠前没有空白，或前半段为空 */
        }
        char *b = p + 1;
        char *b0 = b;
        while (*b == ' ' || *b == '\t') {
            b++;
        }
        if (b == b0 || *b == '\0') {
            continue;   /* 斜杠后没有空白，或后半段为空 */
        }
        char *e = b + strlen(b);
        while (e > b && (e[-1] == ' ' || e[-1] == '\t')) {
            e--;
        }
        *e = '\0';      /* 去掉第二行尾部空白 */
        *a = '\0';      /* 第一行截止到斜杠前的第一个空白 */
        *l1 = text;
        *len1 = (size_t)(a - text);
        *l2 = b;
        *len2 = (size_t)(e - b);
        return;
    }
}

/* 解析一个 [mm:ss.xx] / [mm:ss.xxx] / [mm:ss] 时间标签。
   成功返回 true 并推进 *end；frac_digits 返回小数位数（0/1/2/3）。 */
static bool parse_time_tag(const char *p, uint32_t *out_ms, const char **end,
                           uint8_t *frac_digits)
{
    if (*p != '[') {
        return false;
    }
    p++;

    uint32_t mm = 0;
    int digits = 0;
    while (*p >= '0' && *p <= '9') {
        mm = mm * 10u + (uint32_t)(*p - '0');
        p++;
        if (++digits > 3) {
            return false;
        }
    }
    if (digits == 0 || *p != ':') {
        return false;
    }
    p++;

    uint32_t ss = 0;
    digits = 0;
    while (*p >= '0' && *p <= '9') {
        ss = ss * 10u + (uint32_t)(*p - '0');
        p++;
        if (++digits > 2) {
            return false;
        }
    }
    if (digits == 0 || ss >= 60) {
        return false;
    }

    uint32_t frac = 0;
    int fdigits = 0;
    if (*p == '.' || *p == ':') {
        p++;
        while (*p >= '0' && *p <= '9') {
            frac = frac * 10u + (uint32_t)(*p - '0');
            p++;
            if (++fdigits > 3) {
                return false;
            }
        }
        if (fdigits == 0) {
            return false;
        }
    }
    if (*p != ']') {
        return false;
    }
    p++;

    /* 两位小数是厘秒（×10ms），三位是毫秒，一位是 100ms。
       ⚠ 先保存原始位数再补齐：统计（ms2/ms3）要看原始写法。 */
    uint8_t orig_fdigits = (uint8_t)fdigits;
    while (fdigits < 3) {
        frac *= 10u;
        fdigits++;
    }
    uint64_t total = ((uint64_t)mm * 60u + ss) * 1000u + frac;
    if (total > 0xFFFFFFFFull) {
        return false;
    }
    *out_ms = (uint32_t)total;
    if (frac_digits) {
        *frac_digits = orig_fdigits;
    }
    *end = p;
    return true;
}

/* 不区分大小写比较行首是否为 "[offset:"（避免依赖 strncasecmp 的平台差异） */
static bool is_offset_tag(const char *s)
{
    static const char key[] = "[offset:";
    for (size_t i = 0; key[i] != '\0'; i++) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
        if (c != key[i]) {
            return false;
        }
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* 路径构造                                                             */
/* ------------------------------------------------------------------ */

/* 取歌曲"去扩展名"的长度：最后一个 '/' 之后最后一个 '.' 之前。
   隐藏文件名（".mp3"）不当作扩展名。 */
static size_t song_stem_len(const char *song_path, const char *rel)
{
    const char *base = strrchr(rel, '/');
    base = base ? base + 1 : rel;
    const char *dot = strrchr(base, '.');
    if (dot != NULL && dot != base) {
        return (size_t)(dot - song_path);
    }
    return strlen(song_path);
}

size_t lyrics_build_local_path(const char *song_path, char *buf, size_t buf_size)
{
    if (song_path == NULL || buf == NULL || buf_size == 0) {
        return 0;
    }
    size_t stem_len = song_stem_len(song_path, song_path);
    int n = snprintf(buf, buf_size, "%.*s.lrc", (int)stem_len, song_path);
    if (n < 0 || (size_t)n >= buf_size) {
        return 0;
    }
    return (size_t)n;
}

size_t lyrics_build_ecov_path(const char *song_path, char *buf, size_t buf_size)
{
    if (song_path == NULL || buf == NULL || buf_size == 0) {
        return 0;
    }
    const char *rel = strstr(song_path, "/sdcard/");
    if (rel == NULL) {
        return 0;
    }
    rel += strlen("/sdcard/");
    /* rel 是相对路径（"musics/夜曲.mp3"），去扩展名后插到 .ecov 下 */
    size_t rel_stem = song_stem_len(song_path, rel);
    size_t rel_len = rel_stem - (size_t)(rel - song_path);
    int n = snprintf(buf, buf_size, "/sdcard/.ecov/%.*s.lrc", (int)rel_len, rel);
    if (n < 0 || (size_t)n >= buf_size) {
        return 0;
    }
    return (size_t)n;
}

/* ------------------------------------------------------------------ */
/* 文件读取                                                             */
/* ------------------------------------------------------------------ */

/* 读整个 .lrc 到 PSRAM（size+1，末尾补 '\0'），去掉 UTF-8 BOM。
   fopen 失败返回 NOT_FOUND（调用方据此回退 .ecov 路径）。 */
static esp_err_t lyrics_read_file(const char *path, char **out_buf, size_t *out_size,
                                  uint16_t *flags)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return ESP_ERR_INVALID_RESPONSE;
    }
    long sz = ftell(f);
    if (sz <= 0) {
        ESP_LOGW(TAG, "empty lrc: %s", path);
        fclose(f);
        return ESP_ERR_INVALID_SIZE;
    }
    if (sz > LYRICS_MAX_FILE_BYTES) {
        ESP_LOGW(TAG, "lrc too large (%ld > %d B): %s", sz, LYRICS_MAX_FILE_BYTES, path);
        fclose(f);
        return ESP_ERR_INVALID_SIZE;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return ESP_ERR_INVALID_RESPONSE;
    }

    char *buf = heap_caps_malloc((size_t)sz + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        ESP_LOGE(TAG, "PSRAM alloc %ld B failed: %s", sz, path);
        fclose(f);
        return ESP_ERR_NO_MEM;
    }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (rd != (size_t)sz) {
        ESP_LOGW(TAG, "lrc short read (%u/%ld): %s", (unsigned)rd, sz, path);
        free(buf);
        return ESP_ERR_INVALID_RESPONSE;
    }
    buf[sz] = '\0';

    size_t size = (size_t)sz;
    if (size >= 3 && (uint8_t)buf[0] == 0xEF && (uint8_t)buf[1] == 0xBB &&
        (uint8_t)buf[2] == 0xBF) {
        memmove(buf, buf + 3, size - 3);
        size -= 3;
        buf[size] = '\0';
        if (flags) {
            *flags |= LYRICS_FLAG_BOM;
        }
    }

    *out_buf = buf;
    *out_size = size;
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* 解析                                                                 */
/* ------------------------------------------------------------------ */

/* 按需扩展条目数组（PSRAM）。need 超过 8192 返回 INVALID_SIZE。 */
static esp_err_t lines_reserve(lyrics_t *lyr, uint32_t need)
{
    if (need <= lyr->capacity) {
        return ESP_OK;
    }
    if (need > LYRICS_MAX_ENTRIES) {
        return ESP_ERR_INVALID_SIZE;
    }
    uint32_t cap = lyr->capacity ? lyr->capacity : LYRICS_INIT_CAP;
    while (cap < need) {
        if (cap >= LYRICS_MAX_ENTRIES) {
            cap = LYRICS_MAX_ENTRIES;
            break;
        }
        cap *= 2;
    }
    if (cap > LYRICS_MAX_ENTRIES) {
        cap = LYRICS_MAX_ENTRIES;
    }
    lyrics_line_t *p = heap_caps_realloc(lyr->lines, (size_t)cap * sizeof(lyrics_line_t),
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        ESP_LOGE(TAG, "PSRAM alloc %u lines failed", (unsigned)cap);
        return ESP_ERR_NO_MEM;
    }
    lyr->lines = p;
    lyr->capacity = cap;
    return ESP_OK;
}

/* 追加一条（文本已原地切分，只记偏移/长度） */
static esp_err_t lines_append(lyrics_t *lyr, uint32_t time,
                              const char *l1, uint16_t len1,
                              const char *l2, uint16_t len2)
{
    if (lyr->count >= LYRICS_MAX_ENTRIES) {
        return ESP_ERR_INVALID_SIZE;
    }
    esp_err_t r = lines_reserve(lyr, lyr->count + 1);
    if (r != ESP_OK) {
        return r;
    }
    lyrics_line_t *e = &lyr->lines[lyr->count++];
    e->time = time;
    e->off_line1 = (uint32_t)(l1 - lyr->text);
    e->off_line2 = (l2 != NULL) ? (uint32_t)(l2 - lyr->text) : 0;
    e->len_line1 = len1;
    e->len_line2 = len2;
    return ESP_OK;
}

/* qsort 比较 64 位 key（高 32 位 time，低 32 位原始序号） */
static int cmp_key_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

/* 稳定排序：源文件时间戳乱序时用。key=(time<<32|原始下标) 排序，再按
   原始下标重建条目数组，保证同时间戳的两条仍保持文件中的先后顺序
   （双语歌词的原文/翻译不能颠倒）。 */
static esp_err_t lines_sort(lyrics_t *lyr)
{
    uint32_t n = lyr->count;
    if (n < 2) {
        return ESP_OK;
    }
    uint64_t *keys = heap_caps_malloc((size_t)n * sizeof(uint64_t),
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (keys == NULL) {
        return ESP_ERR_NO_MEM;
    }
    for (uint32_t i = 0; i < n; i++) {
        keys[i] = ((uint64_t)lyr->lines[i].time << 32) | (uint64_t)i;
    }
    qsort(keys, n, sizeof(uint64_t), cmp_key_u64);

    lyrics_line_t *sorted = heap_caps_malloc((size_t)n * sizeof(lyrics_line_t),
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (sorted == NULL) {
        free(keys);
        return ESP_ERR_NO_MEM;
    }
    for (uint32_t i = 0; i < n; i++) {
        sorted[i] = lyr->lines[(uint32_t)(keys[i] & 0xFFFFFFFFu)];
    }
    free(keys);
    free(lyr->lines);
    lyr->lines = sorted;
    lyr->capacity = n;
    return ESP_OK;
}

/* 同时间戳合并双行 + 丢弃重复空行。要求 lines 已按 time 升序。 */
static void lines_merge(lyrics_t *lyr, lyrics_stats_t *st)
{
    uint32_t n = lyr->count;

    /* 规范化：理论上 line1 为空时不会有 line2；防御异常输入 */
    for (uint32_t i = 0; i < n; i++) {
        lyrics_line_t *l = &lyr->lines[i];
        if (l->len_line1 == 0 && l->len_line2 != 0) {
            l->off_line1 = l->off_line2;
            l->len_line1 = l->len_line2;
            l->off_line2 = 0;
            l->len_line2 = 0;
        }
    }

    uint32_t out = 0;
    for (uint32_t i = 0; i < n; i++) {
        lyrics_line_t cur = lyr->lines[i];
        if (out > 0 && lyr->lines[out - 1].time == cur.time) {
            lyrics_line_t *prev = &lyr->lines[out - 1];
            bool prev_blank = text_is_blank(lyr->text + prev->off_line1, prev->len_line1) &&
                              text_is_blank(lyr->text + prev->off_line2, prev->len_line2);
            bool cur_blank = text_is_blank(lyr->text + cur.off_line1, cur.len_line1) &&
                             text_is_blank(lyr->text + cur.off_line2, cur.len_line2);

            if (cur_blank) {
                /* 同时间戳的重复空行（Q:\MP3Player 里有 `[t]//` 占位）直接丢弃 */
                st->dropped_entries++;
                continue;
            }
            if (prev_blank) {
                /* 前一条是空行、当前有内容：用当前内容替换空行 */
                prev->off_line1 = cur.off_line1;
                prev->len_line1 = cur.len_line1;
                prev->off_line2 = cur.off_line2;
                prev->len_line2 = cur.len_line2;
                st->merged_pairs++;
                continue;
            }
            if (prev->len_line2 == 0) {
                /* 前一条单行 → 合并成双行（line1=原文，line2=翻译） */
                prev->off_line2 = cur.off_line1;
                prev->len_line2 = cur.len_line1;
                if (cur.len_line2 != 0) {
                    /* 当前本身已是双行：同时间戳出现第 3 行，丢弃并计数 */
                    st->dropped_entries++;
                }
                st->merged_pairs++;
                continue;
            }
            /* 前一条已经是双行：当前条目另起（保留异常文件的第 3 条，
               避免静默丢歌词；正常情况下不会出现） */
        }
        lyr->lines[out++] = cur;
    }
    lyr->count = out;

    /* 两行内容完全相同 → 按一行显示（需求 2026-12-04）：
       有些歌词把原文重复一遍当翻译，或同时间戳写了两条一模一样的行；
       界面上显示上下两行相同的字既浪费空间也很奇怪。比较用原始字节
       （两行都已去掉首尾空白，长度相同且 memcmp 相等才算一致）。 */
    uint32_t same = 0;
    for (uint32_t i = 0; i < lyr->count; i++) {
        lyrics_line_t *l = &lyr->lines[i];
        if (l->len_line2 != 0 && l->len_line1 == l->len_line2 &&
                memcmp(lyr->text + l->off_line1, lyr->text + l->off_line2,
                       l->len_line1) == 0) {
            l->off_line2 = 0;
            l->len_line2 = 0;
            same++;
        }
    }
    st->same_line_pairs = same;
}

/* 解析已读入 PSRAM 的 UTF-8 文本（原地切分）。
   成功时 lyr->lines/text 由调用方用 lyrics_free 释放。 */
static esp_err_t lyrics_parse(lyrics_t *lyr, char *text, size_t size, lyrics_stats_t *st)
{
    lyr->text = text;
    lyr->text_size = (uint32_t)size;

    size_t bad = 0;
    if (!utf8_valid(text, size, &bad)) {
        ESP_LOGW(TAG, "not valid UTF-8 at byte %u: %s", (unsigned)bad, lyr->path);
        return ESP_ERR_INVALID_RESPONSE;
    }

    lyr->lines = heap_caps_malloc((size_t)LYRICS_INIT_CAP * sizeof(lyrics_line_t),
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (lyr->lines == NULL) {
        ESP_LOGE(TAG, "PSRAM alloc line table failed");
        return ESP_ERR_NO_MEM;
    }
    lyr->capacity = LYRICS_INIT_CAP;
    lyr->count = 0;

    uint32_t last_time = 0;
    bool have_last = false;
    bool unsorted = false;
    bool had_crlf = false;

    char *p = text;
    char *end = text + size;
    while (p < end) {
        char *line = p;
        char *nl = memchr(p, '\n', (size_t)(end - p));
        if (nl != NULL) {
            *nl = '\0';
            p = nl + 1;
        } else {
            p = end;
        }

        size_t len = strlen(line);
        if (len > 0 && line[len - 1] == '\r') {
            line[len - 1] = '\0';
            len--;
            had_crlf = true;
        }
        if (len == 0) {
            continue;
        }

        char *s = line;
        while (*s == ' ' || *s == '\t') {
            s++;
        }
        if (*s != '[') {
            continue;   /* 非标签行（标准 LRC 的歌词都在时间标签后） */
        }

        /* 连续解析行首的一个或多个时间标签（[00:01.00][00:05.00]text） */
        uint32_t times[LYRICS_MAX_TAGS_PER_LINE];
        uint32_t ntimes = 0;
        char *q = s;
        while (*q == '[') {
            uint32_t t = 0;
            uint8_t fdigits = 0;
            const char *qend = NULL;
            if (!parse_time_tag(q, &t, &qend, &fdigits)) {
                break;
            }
            if (fdigits == 2) {
                st->ms2_tags++;
            } else if (fdigits == 3) {
                st->ms3_tags++;
            }
            if (ntimes < LYRICS_MAX_TAGS_PER_LINE) {
                times[ntimes++] = t;
            }
            q = (char *)qend;
            while (*q == ' ' || *q == '\t') {
                q++;
            }
        }

        if (ntimes == 0) {
            /* 不是时间标签：可能是 [offset:±N] / [ti:] / [ar:] / [al:] / [by:] 等 */
            if (is_offset_tag(s)) {
                char *endp = NULL;
                long v = strtol(s + 8, &endp, 10);
                if (endp != NULL && endp != s + 8 && *endp == ']') {
                    if (v > INT32_MAX) {
                        v = INT32_MAX;
                    } else if (v < INT32_MIN) {
                        v = INT32_MIN;
                    }
                    lyr->offset_ms = (int32_t)v;
                }
            }
            continue;
        }

        if (ntimes > 1) {
            st->multi_tag_lines++;
        }

        /* 标签后的文本：去尾部空白，再按 " / " 拆双行 */
        char *lyr_text = q;
        size_t text_len = strlen(lyr_text);
        while (text_len > 0 && (lyr_text[text_len - 1] == ' ' || lyr_text[text_len - 1] == '\t')) {
            lyr_text[--text_len] = '\0';
        }

        char *l1 = lyr_text;
        char *l2 = NULL;
        size_t len1 = text_len;
        size_t len2 = 0;
        split_slash(lyr_text, &l1, &len1, &l2, &len2);
        line_fit(l1, &len1, st, &lyr->flags);
        if (l2 != NULL) {
            line_fit(l2, &len2, st, &lyr->flags);
        }

        for (uint32_t i = 0; i < ntimes; i++) {
            if (have_last && times[i] < last_time) {
                unsorted = true;
            }
            last_time = times[i];
            have_last = true;

            esp_err_t r = lines_append(lyr, times[i], l1, (uint16_t)len1, l2, (uint16_t)len2);
            if (r != ESP_OK) {
                if (r == ESP_ERR_INVALID_SIZE) {
                    ESP_LOGW(TAG, "too many entries (> %d): %s",
                             LYRICS_MAX_ENTRIES, lyr->path);
                }
                return r;
            }
        }
    }

    if (had_crlf) {
        lyr->flags |= LYRICS_FLAG_CRLF;
    }
    if (lyr->count == 0) {
        ESP_LOGD(TAG, "no timed lyric lines: %s", lyr->path);
        return ESP_ERR_NOT_FOUND;
    }
    st->raw_entries = lyr->count;

    /* [offset:] 是整份歌词的毫秒偏移，统一应用并钳到 >=0 */
    if (lyr->offset_ms != 0) {
        int64_t off = lyr->offset_ms;
        for (uint32_t i = 0; i < lyr->count; i++) {
            int64_t t = (int64_t)lyr->lines[i].time + off;
            lyr->lines[i].time = (t < 0) ? 0u : (uint32_t)t;
        }
    }

    if (unsorted) {
        int64_t t0 = esp_timer_get_time();
        esp_err_t r = lines_sort(lyr);
        int64_t t1 = esp_timer_get_time();
        st->sort_us = (uint32_t)(t1 - t0);
        if (r == ESP_OK) {
            lyr->flags |= LYRICS_FLAG_REORDER;
        } else {
            ESP_LOGW(TAG, "sort failed (%s), keep source order: %s",
                     esp_err_to_name(r), lyr->path);
        }
    }

    int64_t m0 = esp_timer_get_time();
    lines_merge(lyr, st);
    int64_t m1 = esp_timer_get_time();
    st->merge_us = (uint32_t)(m1 - m0);

    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                             */
/* ------------------------------------------------------------------ */

esp_err_t lyrics_load(const char *song_path, lyrics_t *out)
{
    if (song_path == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    char *text = NULL;
    size_t size = 0;
    esp_err_t r;

    /* 1. 音频文件内置歌词（ID3v2 USLT/ULT/SYLT/SLT/TXXX、Vorbis comment、©lyr）：
       先提取成 UTF-8 LRC 文本，再走**下面同一套**解析——时间标签/双行/
       [offset:]/排序/统计的行为与 .lrc 完全一致。 */
    int64_t t_read = esp_timer_get_time();
    char src[40] = "";
    r = embedded_lyrics_find(song_path, &text, &size, src, sizeof(src));
    if (r == ESP_OK) {
        int64_t t1 = esp_timer_get_time();
        /* path 里保留来源与歌曲路径，串口摘要一眼能看出是内置还是 .lrc */
        snprintf(out->path, sizeof(out->path), "embedded(%s) %s", src, song_path);
        out->stats.read_us = (uint32_t)(t1 - t_read);
        r = lyrics_parse(out, text, size, &out->stats);
        out->stats.parse_us = (uint32_t)(esp_timer_get_time() - t1);
        if (r == ESP_OK) {
            out->flags |= LYRICS_FLAG_EMBEDDED;
            return ESP_OK;
        }
        /* 内置歌词没有可显示的时间标签（纯文本 USLT 很常见）或编码非法：
           丢掉半成品，继续回退 .lrc（text 已交给 out->text，由 lyrics_free 释放） */
        ESP_LOGD(TAG, "embedded lyrics unusable (%s), fallback to .lrc: %s",
                 esp_err_to_name(r), song_path);
        lyrics_free(out);
        text = NULL;
        size = 0;
    } else if (r != ESP_ERR_NOT_FOUND) {
        /* 标签损坏/超限：不阻止 .lrc 回退 */
        ESP_LOGD(TAG, "embedded lyrics error (%s): %s", esp_err_to_name(r), song_path);
    }

    /* 2. 歌曲同目录同名 .lrc（优先）；3. .ecov 下对应相对路径的 .lrc */
    char path[320];
    uint16_t flags = 0;
    t_read = esp_timer_get_time();
    r = ESP_ERR_NOT_FOUND;
    if (lyrics_build_local_path(song_path, path, sizeof(path)) > 0) {
        r = lyrics_read_file(path, &text, &size, &flags);
    }
    /* 仅当前一处"文件不存在"时回退 */
    if (r == ESP_ERR_NOT_FOUND) {
        if (lyrics_build_ecov_path(song_path, path, sizeof(path)) > 0) {
            r = lyrics_read_file(path, &text, &size, &flags);
        }
    }
    if (r != ESP_OK) {
        return r;
    }

    int64_t t1 = esp_timer_get_time();
    snprintf(out->path, sizeof(out->path), "%s", path);
    out->flags = flags;
    out->stats.read_us = (uint32_t)(t1 - t_read);

    r = lyrics_parse(out, text, size, &out->stats);
    out->stats.parse_us = (uint32_t)(esp_timer_get_time() - t1);
    if (r != ESP_OK) {
        lyrics_free(out);
        return r;
    }
    return ESP_OK;
}

void lyrics_free(lyrics_t *lyr)
{
    if (lyr == NULL) {
        return;
    }
    free(lyr->lines);
    free(lyr->text);
    memset(lyr, 0, sizeof(*lyr));
}

/* ------------------------------------------------------------------ */
/* 实时串口打印（按播放进度）                                            */
/* ------------------------------------------------------------------ */

static void lyrics_lock(void)
{
    if (s_lock != NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static void lyrics_unlock(void)
{
    if (s_lock != NULL) {
        xSemaphoreGive(s_lock);
    }
}

#if CONFIG_LYRICS_SERIAL_LIVE
static void fmt_time(uint32_t ms, char *buf, size_t n);
#endif

/* 在 [0,count) 中找最后一个 time <= pos_ms 的条目；-1 = 还没到第一条。
   条目按 time 升序，二分查找 O(log n)；实时打印与后续播放页共用。 */
int32_t lyrics_find_at(const lyrics_t *lyr, uint32_t pos_ms)
{
    if (lyr == NULL || lyr->count == 0) {
        return -1;
    }
    uint32_t lo = 0;
    uint32_t hi = lyr->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (lyr->lines[mid].time <= pos_ms) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return (int32_t)lo - 1;
}

/* 拉取式接口：给定播放位置，返回当前条目索引（-1=第一条之前/无歌词）。
   这是歌词系统的核心（**不主动通知**）：串口调试任务现在调用它，未来播放页
   的 UI timer 也调用它。调试开关打开时索引变化打印到串口。

   性能：缓存当前条目 + 上次位置。绝大多数 100ms 拉取都落在当前条目的
   [lines[idx].time, lines[idx+1].time) 区间内，直接返回缓存索引，不二分；
   只有换行/seek/回退等超出区间时才重新二分。

   ⚠ 锁内打印：调用方是低频轮询（100ms），歌词通常每 2~5 秒才换一行，
   UART 写 6~10ms 不会成为瓶颈。 */
int32_t lyrics_tick(uint32_t pos_ms)
{
    int32_t idx = -1;
    lyrics_lock();
    if (s_current != NULL && s_current->count > 0) {
        idx = s_last_index;
        bool in_range = false;

        if (idx >= 0 && idx < (int32_t)s_current->count) {
            if (pos_ms == s_last_pos_ms) {
                /* 位置没变（暂停/同一 tick）：直接返回缓存条目 */
                in_range = true;
            } else {
                const uint32_t start = s_current->lines[idx].time;
                const uint32_t end = (idx + 1 < (int32_t)s_current->count)
                                         ? s_current->lines[idx + 1].time
                                         : UINT32_MAX;
                in_range = (pos_ms >= start && pos_ms < end);
            }
        } else if (idx < 0) {
            /* 还没到第一条：pos 仍小于 lines[0].time 就继续返回 -1 */
            in_range = (pos_ms < s_current->lines[0].time);
        }

        if (!in_range) {
            idx = lyrics_find_at(s_current, pos_ms);
            if (idx != s_last_index) {
                s_last_index = idx;
#if CONFIG_LYRICS_SERIAL_LIVE
                if (idx >= 0) {
                    const lyrics_line_t *l = &s_current->lines[idx];
                    char tb[24];
                    fmt_time(l->time, tb, sizeof(tb));
                    if (l->len_line1 != 0) {
                        ESP_LOGI(TAG, "[%s] %s", tb, s_current->text + l->off_line1);
                    } else {
                        ESP_LOGI(TAG, "[%s] <blank>", tb);
                    }
                    if (l->len_line2 != 0) {
                        /* 12 空格 = "[00:00.000] " 的宽度，第二行与第一行文本左对齐 */
                        ESP_LOGI(TAG, "            %s", s_current->text + l->off_line2);
                    }
                }
#endif
            }
        }
        s_last_pos_ms = pos_ms;
    }
    lyrics_unlock();
    return idx;
}

#if CONFIG_LYRICS_SERIAL_LIVE
/* 串口调试打印：普通 100ms 轮询任务。未来播放页接入后由 UI timer 拉取，
   这个任务只在调试开关打开时存在。 */
static void lyrics_print_task(void *arg)
{
    (void)arg;
    while (s_task_run) {
        if (mp3_player_get_state() == MP3_STATE_PLAYING) {
            (void)lyrics_tick(mp3_player_get_position_ms());
        }
        vTaskDelay(pdMS_TO_TICKS(LYRICS_TICK_MS));
    }
    s_task = NULL;
    task_psram_delete_self();
}

/* 切歌时只打印一行摘要（不再全量刷屏） */
static void lyrics_log_summary(const lyrics_t *lyr)
{
    uint32_t dbl = 0;
    for (uint32_t i = 0; i < lyr->count; i++) {
        if (lyr->lines[i].len_line2 != 0) {
            dbl++;
        }
    }
    ESP_LOGI(TAG, "loaded %s: %u B, %u entries (%u double, %u same-line), "
                  "read=%uus parse=%uus",
             lyr->path, (unsigned)lyr->text_size, (unsigned)lyr->count,
             (unsigned)dbl, (unsigned)lyr->stats.same_line_pairs,
             (unsigned)lyr->stats.read_us, (unsigned)lyr->stats.parse_us);
}
#endif /* CONFIG_LYRICS_SERIAL_LIVE */

esp_err_t lyrics_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            ESP_LOGE(TAG, "create mutex failed");
            return ESP_ERR_NO_MEM;
        }
    }
#if CONFIG_LYRICS_SERIAL_LIVE
    /* 调试打印任务：普通 100ms 轮询（未来 UI 不需要它）。若旧任务尚未退出
       （deinit 后立即 init），置 true 让它继续；没有任务才创建。 */
    s_task_run = true;
    if (s_task == NULL) {
        BaseType_t r = task_create_psram_stack(lyrics_print_task, "lyrics_print",
                                               LYRICS_TASK_STACK, NULL,
                                               LYRICS_TASK_PRIO, &s_task,
                                               LYRICS_TASK_CORE);
        if (r != pdPASS) {
            s_task = NULL;
            s_task_run = false;
            ESP_LOGW(TAG, "create serial print task failed");
            return ESP_ERR_NO_MEM;
        }
        ESP_LOGI(TAG, "serial lyrics print task started (%d ms poll)", LYRICS_TICK_MS);
    }
#endif
    return ESP_OK;
}

void lyrics_deinit(void)
{
    if (s_task != NULL) {
        s_task_run = false;
        /* 任务最长睡 100ms、打印一行几十 ms：等 2s 自然退出。
           **不强删**：任务可能正在 ESP_LOG 内持有日志锁；即使未退出，
           lyrics_unload 也安全（任务只在歌词锁内读 s_current，释放后 NULL）。 */
        for (int i = 0; i < 200 && s_task != NULL; i++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (s_task != NULL) {
            ESP_LOGW(TAG, "serial print task still running, leave it to exit");
        }
    }
    lyrics_unload();
}

/* 锁内摘掉当前歌词（调用方负责在锁外 free 返回值）。
   同时重置缓存索引/位置、递增代次、把状态置为"未加载"。 */
static lyrics_t *lyrics_detach_locked(void)
{
    lyrics_t *old = s_current;
    s_current = NULL;
    s_last_index = -1;
    s_last_pos_ms = 0;
    s_generation++;
    s_state = LYRICS_STATE_NONE;
    return old;
}

esp_err_t lyrics_load_current(const char *song_path)
{
    if (song_path == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    /* 1. 先摘掉旧歌词：切歌后打印任务/播放页不应拿新播放位置去匹配旧歌词 */
    lyrics_lock();
    lyrics_t *old = lyrics_detach_locked();
    lyrics_unlock();
    if (old != NULL) {
        lyrics_free(old);
        free(old);
    }

    /* 2. 解析新歌词（读 SD + 解析约几十 ms；不持锁，打印任务此时无歌词可打） */
    lyrics_t *n = calloc(1, sizeof(*n));
    if (n == NULL) {
        ESP_LOGE(TAG, "alloc lyrics handle failed");
        lyrics_lock();
        s_state = LYRICS_STATE_INVALID;
        lyrics_unlock();
        return ESP_ERR_NO_MEM;
    }
    esp_err_t r = lyrics_load(song_path, n);
    if (r != ESP_OK) {
        /* 文件不存在 → "无歌词"；能读到但解析失败/超限/非 UTF-8 → "无效歌词" */
        lyrics_state_t st = (r == ESP_ERR_NOT_FOUND) ? LYRICS_STATE_NO_FILE
                                                     : LYRICS_STATE_INVALID;
        lyrics_lock();
        s_state = st;
        lyrics_unlock();
        free(n);
        if (r == ESP_ERR_NOT_FOUND) {
            ESP_LOGD(TAG, "no lyrics: %s", song_path);
        } else {
            ESP_LOGW(TAG, "lyrics load failed (%s): %s", esp_err_to_name(r), song_path);
        }
        return r;
    }
    if (n->count == 0) {
        /* 文件能读、UTF-8 也合法，但一个时间标签都没有（纯文本/纯元数据）：
           界面上算"无效歌词"，不保留空数据 */
        lyrics_lock();
        s_state = LYRICS_STATE_INVALID;
        lyrics_unlock();
        lyrics_free(n);
        free(n);
        ESP_LOGW(TAG, "lyrics has no timed lines: %s", song_path);
        return ESP_ERR_INVALID_RESPONSE;
    }

    /* 3. 挂上新歌词；下次打印 tick 从当前播放位置对应的行开始 */
    lyrics_lock();
    s_current = n;
    s_last_index = -1;
    s_last_pos_ms = 0;
    s_generation++;
    s_state = LYRICS_STATE_OK;
    lyrics_unlock();

#if CONFIG_LYRICS_SERIAL_LIVE
    lyrics_log_summary(n);
#endif
    return ESP_OK;
}

const lyrics_t *lyrics_get_current(void)
{
    return s_current;
}

lyrics_state_t lyrics_get_state(void)
{
    lyrics_lock();
    lyrics_state_t st = s_state;
    lyrics_unlock();
    return st;
}

uint32_t lyrics_view_lock(void)
{
    if (s_lock == NULL) {
        return 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    return s_generation;
}

void lyrics_view_unlock(void)
{
    lyrics_unlock();
}

void lyrics_unload(void)
{
    lyrics_lock();
    lyrics_t *old = lyrics_detach_locked();
    lyrics_unlock();
    if (old != NULL) {
        lyrics_free(old);
        free(old);
    }
}

/* ------------------------------------------------------------------ */
/* 串口打印                                                             */
/* ------------------------------------------------------------------ */

#if CONFIG_LYRICS_SERIAL_LIVE
static void fmt_time(uint32_t ms, char *buf, size_t n)
{
    unsigned mm = (unsigned)(ms / 60000u);
    unsigned ss = (unsigned)((ms / 1000u) % 60u);
    unsigned mmm = (unsigned)(ms % 1000u);
    snprintf(buf, n, "%02u:%02u.%03u", mm, ss, mmm);
}
#endif
