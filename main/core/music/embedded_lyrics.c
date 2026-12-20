#include "core/music/embedded_lyrics.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdbool.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "sdkconfig.h"

#if CONFIG_AUDIO_ENABLE_AAC
#include "core/audio_decoders/mp4_demux.h"
#endif

static const char *TAG = "embedded_lyrics";

/* 歌词文本上限：与 lyrics.h 的 LYRICS_MAX_FILE_BYTES 一致（超限按整行截断）。
   ⚠ 改了这里要同步 lyrics.h，否则解析器会判"无效歌词"。 */
#define EL_MAX_TEXT_BYTES   (256u * 1024u)
/* 单个 ID3 帧体 / 注释块上限：歌词帧常见几十 KB，1MB 足够，避免把 PSRAM
   峰值拉高（封面 APIC 帧虽然更大，但这里根本不会去读它） */
#define EL_MAX_BLOCK_BYTES  (1024u * 1024u)
/* OGG 单页最大正文：255 个 segment × 255 字节 */
#define EL_OGG_PAGE_BODY    (255u * 255u)

#define EL_ARRAY_SIZE(a)    (sizeof(a) / sizeof((a)[0]))

/* UTF-8 文本缓冲：以 '\0' 结尾；cap 是有效字节上限（不含结尾符） */
typedef struct {
    char    *buf;
    uint32_t len;
    uint32_t cap;
    bool     overflow;   /* 超过上限：后续写入丢弃 */
} el_text_t;

/* 当前挑中的最优候选（score 越大越好；同分保留先出现的） */
typedef struct {
    char    *buf;        /* 已归一化、已补 '\n'、'\0' 结尾 */
    uint32_t len;
    int      score;      /* -1 = 还没有候选 */
    char     source[24]; /* "USLT:chi" / "VORBIS:LYRICS" 等 */
} el_best_t;

/* ------------------------------------------------------------------ */
/* 基础工具                                                             */
/* ------------------------------------------------------------------ */

static void *el_alloc(size_t size)
{
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return (p != NULL) ? p : malloc(size);
}

static uint32_t el_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint32_t el_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ID3v2 的 synchsafe 整数：每字节只用低 7 位 */
static uint32_t el_synchsafe32(const uint8_t *p)
{
    return ((uint32_t)(p[0] & 0x7F) << 21) |
           ((uint32_t)(p[1] & 0x7F) << 14) |
           ((uint32_t)(p[2] & 0x7F) << 7) |
           (uint32_t)(p[3] & 0x7F);
}

static bool el_text_init(el_text_t *t, uint32_t cap)
{
    memset(t, 0, sizeof(*t));
    /* +2：一个结尾符 + 末尾补 '\n' 的余量（补完还要再写 '\0'） */
    t->buf = el_alloc((size_t)cap + 2);
    if (t->buf == NULL) {
        return false;
    }
    t->buf[0] = '\0';
    t->cap = cap;
    return true;
}

static void el_text_free(el_text_t *t)
{
    if (t == NULL) {
        return;
    }
    free(t->buf);
    memset(t, 0, sizeof(*t));
}

static void el_text_reset(el_text_t *t)
{
    t->len = 0;
    t->overflow = false;
    if (t->buf != NULL) {
        t->buf[0] = '\0';
    }
}

/* 追加原始字节（UTF-8 校验留给歌词解析器；这里只保证不越界） */
static void el_text_put(el_text_t *t, const char *p, size_t n)
{
    if (t->overflow || n == 0) {
        return;
    }
    if (t->len + n > t->cap) {
        /* 超限：尽量填满，之后不再接收（归一化时会按整行截断） */
        t->overflow = true;
        n = t->cap - t->len;
    }
    memcpy(t->buf + t->len, p, n);
    t->len += (uint32_t)n;
    t->buf[t->len] = '\0';
}

/* 追加一个 Unicode 码点（UTF-8 编码） */
static void el_text_cp(el_text_t *t, uint32_t cp)
{
    char tmp[4];
    size_t n;
    if (cp < 0x80u) {
        tmp[0] = (char)cp;
        n = 1;
    } else if (cp < 0x800u) {
        tmp[0] = (char)(0xC0u | (cp >> 6));
        tmp[1] = (char)(0x80u | (cp & 0x3Fu));
        n = 2;
    } else if (cp < 0x10000u) {
        tmp[0] = (char)(0xE0u | (cp >> 12));
        tmp[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[2] = (char)(0x80u | (cp & 0x3Fu));
        n = 3;
    } else {
        tmp[0] = (char)(0xF0u | (cp >> 18));
        tmp[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        tmp[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        tmp[3] = (char)(0x80u | (cp & 0x3Fu));
        n = 4;
    }
    el_text_put(t, tmp, n);
}

/* ------------------------------------------------------------------ */
/* 文本解码（ID3 编码 → UTF-8）                                          */
/* ------------------------------------------------------------------ */

static void el_decode_latin1(const uint8_t *p, size_t n, el_text_t *out)
{
    for (size_t i = 0; i < n; i++) {
        if (p[i] == 0) {
            break;   /* NUL 之后是填充 */
        }
        el_text_cp(out, p[i]);
    }
}

/* UTF-16 → UTF-8：遇到 NUL 结束（标签正文用 NUL 补位），代理对合并 */
static void el_decode_utf16(const uint8_t *p, size_t n, bool be, el_text_t *out)
{
    for (size_t i = 0; i + 1 < n; i += 2) {
        uint32_t u = be ? (((uint32_t)p[i] << 8) | p[i + 1])
                        : (((uint32_t)p[i + 1] << 8) | p[i]);
        if (u == 0) {
            break;
        }
        if (u == 0xFEFFu) {
            continue;   /* 内嵌 BOM */
        }
        if (u >= 0xD800u && u <= 0xDBFFu) {
            if (i + 3 < n) {
                uint32_t lo = be ? (((uint32_t)p[i + 2] << 8) | p[i + 3])
                                 : (((uint32_t)p[i + 3] << 8) | p[i + 2]);
                if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                    u = 0x10000u + ((u - 0xD800u) << 10) + (lo - 0xDC00u);
                    i += 2;
                } else {
                    u = 0xFFFDu;
                }
            } else {
                u = 0xFFFDu;
            }
        } else if (u >= 0xDC00u && u <= 0xDFFFu) {
            u = 0xFFFDu;   /* 落单的低代理 */
        }
        el_text_cp(out, u);
    }
}

/* ID3 文本编码：0=ISO-8859-1、1=UTF-16(BOM)、2=UTF-16BE、3=UTF-8 */
static void el_decode(uint8_t enc, const uint8_t *p, size_t n, el_text_t *out)
{
    if (n == 0) {
        return;
    }
    switch (enc) {
    case 1:
        if (n >= 2 && p[0] == 0xFF && p[1] == 0xFE) {
            el_decode_utf16(p + 2, n - 2, false, out);
        } else if (n >= 2 && p[0] == 0xFE && p[1] == 0xFF) {
            el_decode_utf16(p + 2, n - 2, true, out);
        } else {
            el_decode_utf16(p, n, false, out);   /* 没 BOM 时按小端（与 PC 工具一致） */
        }
        break;
    case 2:
        el_decode_utf16(p, n, true, out);
        break;
    case 3:
        /* UTF-8 原文：NUL/BOM 由归一化处理 */
        el_text_put(out, (const char *)p, n);
        break;
    default:
        el_decode_latin1(p, n, out);
        break;
    }
}

/* 归一化：去首个 NUL 之后的内容 → 去 BOM → CRLF/CR → LF → 去尾部空白 →
   按 256KB 整行截断 → 末尾补一个 '\n'。 */
static void el_normalize(el_text_t *t)
{
    char *z = memchr(t->buf, '\0', t->len);
    if (z != NULL) {
        t->len = (uint32_t)(z - t->buf);
    }
    if (t->len >= 3 && (uint8_t)t->buf[0] == 0xEF && (uint8_t)t->buf[1] == 0xBB &&
        (uint8_t)t->buf[2] == 0xBF) {
        memmove(t->buf, t->buf + 3, t->len - 3);
        t->len -= 3;
    }
    uint32_t w = 0;
    for (uint32_t r = 0; r < t->len; r++) {
        char c = t->buf[r];
        if (c == '\r') {
            if (r + 1 < t->len && t->buf[r + 1] == '\n') {
                continue;   /* CRLF：只留后面的 LF */
            }
            c = '\n';
        }
        t->buf[w++] = c;
    }
    t->len = w;
    while (t->len > 0 && (t->buf[t->len - 1] == '\n' || t->buf[t->len - 1] == '\r' ||
                          t->buf[t->len - 1] == ' ' || t->buf[t->len - 1] == '\t')) {
        t->len--;
    }
    if (t->len > EL_MAX_TEXT_BYTES) {
        t->len = EL_MAX_TEXT_BYTES;
    }
    /* 超上限：按最后一个换行整行截断，并给末尾的 '\n' 留 1 字节
       （上限与 lyrics.h 的 LYRICS_MAX_FILE_BYTES 一致，不能补出 256KB+1） */
    if (t->len >= EL_MAX_TEXT_BYTES) {
        uint32_t cut = EL_MAX_TEXT_BYTES - 1u;
        while (cut > 0 && t->buf[cut - 1] != '\n') {
            cut--;   /* 不切坏多字节字符 */
        }
        t->len = cut;
    }
    if (t->len > 0) {
        t->buf[t->len++] = '\n';
    }
    t->buf[t->len] = '\0';
}

/* 文本里是否有可识别的时间标签（[mm:ss] / [mm:ss.x / .xx / .xxx] / [mm:ss:xx]） */
static bool el_has_time_tag(const char *s, size_t n)
{
    for (size_t i = 0; i + 3 < n; i++) {
        if (s[i] != '[') {
            continue;
        }
        size_t j = i + 1;
        size_t digits = 0;
        while (j < n && s[j] >= '0' && s[j] <= '9' && digits < 4) {
            j++;
            digits++;
        }
        if (digits < 1 || digits > 3 || j >= n || s[j] != ':') {
            continue;
        }
        j++;
        digits = 0;
        while (j < n && s[j] >= '0' && s[j] <= '9' && digits < 3) {
            j++;
            digits++;
        }
        if (digits < 1 || digits > 2) {
            continue;
        }
        if (j < n && (s[j] == '.' || s[j] == ':')) {
            j++;
            digits = 0;
            while (j < n && s[j] >= '0' && s[j] <= '9' && digits < 4) {
                j++;
                digits++;
            }
            if (digits < 1 || digits > 3) {
                continue;
            }
        }
        if (j < n && s[j] == ']') {
            return true;
        }
    }
    return false;
}

/* 3 字母语言码（ID3 USLT/SYLT 里的），只留字母数字 */
static void el_lang3(const uint8_t *p, char *out)
{
    int n = 0;
    for (int i = 0; i < 3; i++) {
        char c = (char)p[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            out[n++] = c;
        }
    }
    out[n] = '\0';
}

/* 中文（chi/zho/cmn/zh）优先：曲库里常见同一首歌 chi + eng 两份歌词。
   ID3 给的是 3 字母码；Vorbis 的 LANGUAGE 可能是 zh-CN，所以按前缀比。 */
static bool el_lang_preferred(const char *lang)
{
    static const char *const zh[] = { "chi", "zho", "cmn", "zh" };
    if (lang[0] == '\0') {
        return false;
    }
    for (size_t i = 0; i < EL_ARRAY_SIZE(zh); i++) {
        if (strncasecmp(lang, zh[i], strlen(zh[i])) == 0) {
            return true;
        }
    }
    return false;
}

/* 候选比较：score 大者胜，同分保留先出现的（= 帧/键的先后顺序） */
static void el_best_offer(el_best_t *best, el_text_t *t, int score, const char *src)
{
    el_normalize(t);
    if (t->len == 0) {
        el_text_free(t);
        return;
    }
    if (score <= best->score) {
        el_text_free(t);
        return;
    }
    free(best->buf);
    best->buf = t->buf;
    best->len = t->len;
    best->score = score;
    snprintf(best->source, sizeof(best->source), "%s", src);
    memset(t, 0, sizeof(*t));   /* 所有权转移给 best */
}

/* ------------------------------------------------------------------ */
/* ID3v2：USLT/ULT（非同步）、SYLT/SLT（同步）、TXXX（自定义）           */
/* ------------------------------------------------------------------ */

static int el_id3_enc_width(uint8_t enc)
{
    return (enc == 1 || enc == 2) ? 2 : 1;   /* UTF-16 的终止符是 00 00 */
}

/* 找 ID3 字符串的终止符，返回终止符起点；没有则返回 end。
   ⚠ 起点必须是"编码字节之后"的那一段（USLT 是 +4、TXXX 是 +1、SYLT 是 +6），
     调用方传进来的 p 就是该段开头，按 2 字节步进正好与 UTF-16 码元对齐。 */
static const uint8_t *el_id3_term(const uint8_t *p, const uint8_t *end, uint8_t enc)
{
    if (p >= end) {
        return end;
    }
    if (enc == 1 || enc == 2) {
        for (const uint8_t *q = p; q + 1 < end; q += 2) {
            if (q[0] == 0 && q[1] == 0) {
                return q;
            }
        }
        return end;
    }
    const uint8_t *z = memchr(p, 0, (size_t)(end - p));
    return (z != NULL) ? z : end;
}

/* USLT / ULT：编码(1) + 语言(3) + 内容描述（终止符）+ 歌词正文 */
static void el_id3_uslt(const char *frame, const uint8_t *p, size_t len, el_best_t *best)
{
    if (len < 5) {
        return;
    }
    uint8_t enc = p[0];
    char lang[4];
    el_lang3(p + 1, lang);

    const uint8_t *end = p + len;
    const uint8_t *term = el_id3_term(p + 4, end, enc);
    const uint8_t *txt = term + el_id3_enc_width(enc);
    if (txt >= end) {
        return;
    }

    el_text_t t;
    if (!el_text_init(&t, EL_MAX_TEXT_BYTES)) {
        ESP_LOGW(TAG, "alloc lyrics buffer failed (%s)", frame);
        return;
    }
    el_decode(enc, txt, (size_t)(end - txt), &t);

    bool timed = el_has_time_tag(t.buf, t.len);
    int score = (timed ? 2 : 0) + (el_lang_preferred(lang) ? 1 : 0);
    if (!timed) {
        /* 纯文本歌词（没有时间标签）解析器会判成"无歌词"；这里先记调试日志，
           真正的回退由 lyrics.c 决定（可能还有 .lrc 文件） */
        ESP_LOGD(TAG, "%s%s%s 没有时间标签（%u B），仍交给解析器判定",
                 frame, (lang[0] != '\0') ? ":" : "", lang, (unsigned)t.len);
    }
    char src[24];
    snprintf(src, sizeof(src), "%s%s%s", frame, (lang[0] != '\0') ? ":" : "", lang);
    el_best_offer(best, &t, score, src);
}

/* 把一段文本压成单行（SYLT 一个事件里可能塞了多行） */
static void el_collapse_line(el_text_t *t)
{
    uint32_t w = 0;
    for (uint32_t r = 0; r < t->len; r++) {
        char c = t->buf[r];
        if (c == '\r' || c == '\n' || c == '\t') {
            c = ' ';
        }
        if (c == ' ' && (w == 0 || t->buf[w - 1] == ' ')) {
            continue;   /* 合并连续空格 */
        }
        t->buf[w++] = c;
    }
    while (w > 0 && t->buf[w - 1] == ' ') {
        w--;
    }
    t->len = w;
    t->buf[w] = '\0';
}

/* [mm:ss.cc]（厘秒精度，与 PC 工具 LrcText.FormatTimeTag 一致） */
static void el_format_time_tag(uint32_t ms, char *buf, size_t n)
{
    uint32_t cs = ms / 10u;
    unsigned mm = (unsigned)(cs / 6000u);
    unsigned ss = (unsigned)((cs / 100u) % 60u);
    unsigned cc = (unsigned)(cs % 100u);
    snprintf(buf, n, "[%02u:%02u.%02u]", mm, ss, cc);
}

/* SYLT / SLT：编码(1) + 语言(3) + 时间格式(1) + 内容类型(1) + 描述（终止符）+
   重复的 ["文本"（终止符）+ uint32 时间戳]。时间格式 2 = 毫秒（可转 LRC），
   1 = MPEG 帧序号（脱离帧头无法换算，跳过）。 */
static void el_id3_sylt(const char *frame, const uint8_t *p, size_t len, el_best_t *best)
{
    if (len < 7) {
        return;
    }
    uint8_t enc = p[0];
    char lang[4];
    el_lang3(p + 1, lang);
    uint8_t time_fmt = p[4];
    uint8_t content = p[5];

    if (content != 0 && content != 1) {
        ESP_LOGD(TAG, "%s 内容类型不是歌词（%u），跳过", frame, (unsigned)content);
        return;
    }
    if (time_fmt != 2) {
        ESP_LOGD(TAG, "%s 时间戳不是毫秒（format=%u），无法转 LRC", frame, (unsigned)time_fmt);
        return;
    }

    const uint8_t *end = p + len;
    const size_t w = (size_t)el_id3_enc_width(enc);
    const uint8_t *term = el_id3_term(p + 6, end, enc);
    const uint8_t *q = term + w;

    el_text_t t;
    el_text_t line;
    if (!el_text_init(&t, EL_MAX_TEXT_BYTES)) {
        return;
    }
    if (!el_text_init(&line, 1024)) {
        el_text_free(&t);
        return;
    }

    while (q + w <= end) {
        const uint8_t *te = el_id3_term(q, end, enc);
        if (te >= end) {
            break;
        }
        el_text_reset(&line);
        el_decode(enc, q, (size_t)(te - q), &line);
        el_collapse_line(&line);
        q = te + w;

        if (q + 4 > end) {
            break;
        }
        uint32_t ts = el_be32(q);
        q += 4;

        /* 末尾常用一个空文本 + 0 时间戳做终止符 */
        if (line.len == 0) {
            continue;
        }
        char tag[20];
        el_format_time_tag(ts, tag, sizeof(tag));
        el_text_put(&t, tag, strlen(tag));
        el_text_put(&t, line.buf, line.len);
        el_text_put(&t, "\n", 1);
    }
    el_text_free(&line);

    if (t.len == 0) {
        el_text_free(&t);
        return;
    }
    char src[24];
    snprintf(src, sizeof(src), "%s%s%s", frame, (lang[0] != '\0') ? ":" : "", lang);
    el_best_offer(best, &t, 2 + (el_lang_preferred(lang) ? 1 : 0), src);
}

/* 大小写不敏感、忽略首尾空白地比较 TXXX 的"描述" */
static bool el_key_match(const el_text_t *key, const char *want)
{
    uint32_t b = 0;
    uint32_t e = key->len;
    while (b < e && (key->buf[b] == ' ' || key->buf[b] == '\t' ||
                     key->buf[b] == '\r' || key->buf[b] == '\n')) {
        b++;
    }
    while (e > b && (key->buf[e - 1] == ' ' || key->buf[e - 1] == '\t' ||
                     key->buf[e - 1] == '\r' || key->buf[e - 1] == '\n')) {
        e--;
    }
    size_t wl = strlen(want);
    if ((size_t)(e - b) != wl) {
        return false;
    }
    for (size_t i = 0; i < wl; i++) {
        char c = key->buf[b + i];
        if (c >= 'a' && c <= 'z') {
            c = (char)(c - 'a' + 'A');
        }
        char d = want[i];
        if (d >= 'a' && d <= 'z') {
            d = (char)(d - 'a' + 'A');
        }
        if (c != d) {
            return false;
        }
    }
    return true;
}

/* TXXX：编码(1) + 描述（终止符）+ 值 */
static void el_id3_txxx(const uint8_t *p, size_t len, el_best_t *best)
{
    static const char *const keys[] = {
        "LYRICS", "LYRIC", "UNSYNCEDLYRICS", "UNSYNCED LYRICS",
        "SYNCEDLYRICS", "SYNCED LYRICS",
    };
    if (len < 2) {
        return;
    }
    uint8_t enc = p[0];
    const uint8_t *end = p + len;
    const uint8_t *term = el_id3_term(p + 1, end, enc);
    if (term >= end) {
        return;
    }
    const uint8_t *val = term + el_id3_enc_width(enc);
    if (val >= end) {
        return;
    }

    el_text_t key;
    if (!el_text_init(&key, 64)) {
        return;
    }
    el_decode(enc, p + 1, (size_t)(term - (p + 1)), &key);
    const char *hit = NULL;
    for (size_t i = 0; i < EL_ARRAY_SIZE(keys); i++) {
        if (el_key_match(&key, keys[i])) {
            hit = keys[i];
            break;
        }
    }
    el_text_free(&key);
    if (hit == NULL) {
        return;
    }

    el_text_t t;
    if (!el_text_init(&t, EL_MAX_TEXT_BYTES)) {
        return;
    }
    el_decode(enc, val, (size_t)(end - val), &t);
    char src[32];
    snprintf(src, sizeof(src), "TXXX:%s", hit);
    el_best_offer(best, &t, el_has_time_tag(t.buf, t.len) ? 2 : 0, src);
}

/* 在 f 的 [tag_off, tag_off + tag_size) 上解析一个完整 ID3v2 标签。
   ⚠ 逐帧 fseek 跳过不需要的帧（APIC 封面往往几百 KB，但这里根本不读它），
     只有歌词帧才真的读入内存。 */
static void el_id3_scan(FILE *f, long tag_off, long tag_size, el_best_t *best)
{
    if (tag_size < 10) {
        return;
    }
    uint8_t hdr[10];
    if (fseek(f, tag_off, SEEK_SET) != 0 ||
        fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr) ||
        memcmp(hdr, "ID3", 3) != 0) {
        return;
    }
    uint8_t ver = hdr[3];
    uint8_t flags = hdr[5];
    uint32_t body = el_synchsafe32(hdr + 6);
    if (body == 0) {
        return;
    }
    if ((long)body > tag_size - 10) {
        body = (uint32_t)(tag_size - 10);   /* 以实际可读范围为准（WAV chunk 可能略小） */
    }

    long pos = tag_off + 10;
    const long end = pos + (long)body;

    /* 扩展头：v2.3 的长度不含自身，v2.4 含自身 */
    if (flags & 0x40) {
        uint8_t e[4];
        if (fseek(f, pos, SEEK_SET) != 0 || fread(e, 1, 4, f) != 4) {
            return;
        }
        uint32_t ext = (ver >= 4) ? el_synchsafe32(e) : el_be32(e);
        long skip = (ver >= 4) ? (long)ext : (long)ext + 4;
        if (skip <= 0 || pos + skip > end) {
            return;
        }
        pos += skip;
    }

    const long frame_hdr = (ver == 2) ? 6 : 10;
    while (pos + frame_hdr <= end) {
        uint8_t fh[10];
        if (fseek(f, pos, SEEK_SET) != 0 ||
            fread(fh, 1, (size_t)frame_hdr, f) != (size_t)frame_hdr) {
            break;
        }
        char id[5] = {0};
        uint32_t size;
        if (ver == 2) {
            memcpy(id, fh, 3);
            size = ((uint32_t)fh[3] << 16) | ((uint32_t)fh[4] << 8) | fh[5];
        } else {
            memcpy(id, fh, 4);
            size = (ver >= 4) ? el_synchsafe32(fh + 4) : el_be32(fh + 4);
        }
        if (id[0] == '\0' || size == 0) {
            break;   /* 进入 padding */
        }
        const long body_off = pos + frame_hdr;
        if (body_off + (long)size > end) {
            break;   /* 帧体越界：标签损坏，停止 */
        }

        bool is_uslt = (strcmp(id, "USLT") == 0 || strcmp(id, "ULT") == 0);
        bool is_sylt = (strcmp(id, "SYLT") == 0 || strcmp(id, "SLT") == 0);
        bool is_txxx = (strcmp(id, "TXXX") == 0);
        if ((is_uslt || is_sylt || is_txxx) && size <= EL_MAX_BLOCK_BYTES) {
            uint8_t *payload = el_alloc(size);
            if (payload != NULL) {
                if (fseek(f, body_off, SEEK_SET) == 0 && fread(payload, 1, size, f) == size) {
                    if (is_uslt) {
                        el_id3_uslt(id, payload, size, best);
                    } else if (is_sylt) {
                        el_id3_sylt(id, payload, size, best);
                    } else {
                        el_id3_txxx(payload, size, best);
                    }
                }
                free(payload);
            }
        }
        pos = body_off + (long)size;
    }
}

/* MP3：文件头就是 ID3v2 标签 */
static void el_mp3_scan(const char *path, el_best_t *best)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return;
    }
    uint8_t hdr[10];
    if (fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr) && memcmp(hdr, "ID3", 3) == 0) {
        uint32_t body = el_synchsafe32(hdr + 6);
        if (body != 0) {
            long total = 10 + (long)body + ((hdr[5] & 0x10) ? 10 : 0);   /* v2.4 footer */
            el_id3_scan(f, 0, total, best);
        }
    }
    fclose(f);
}

/* ------------------------------------------------------------------ */
/* FLAC / OGG Vorbis：Vorbis comment                                    */
/* ------------------------------------------------------------------ */

static bool el_key_eq(const uint8_t *p, size_t len, const char *key)
{
    size_t klen = strlen(key);
    return len == klen && strncasecmp((const char *)p, key, klen) == 0;
}

/* 解析 Vorbis comment 体（vendor + count + 条目），挑歌词。
   ⚠ 键顺序与 PC 工具一致：SYNCEDLYRICS > LYRICS > UNSYNCEDLYRICS > LYRIC；
     中文优先用整份 comment 里的 LANGUAGE 字段判断（Vorbis 没有逐条语言）。 */
static void el_vorbis_comment(const uint8_t *p, size_t len, el_best_t *best)
{
    static const char *const keys[] = {
        "SYNCEDLYRICS", "LYRICS", "UNSYNCEDLYRICS", "LYRIC",
    };
    const uint8_t *end = p + len;
    if (len < 8) {
        return;
    }
    uint32_t vendor = el_le32(p);
    p += 4;
    if (vendor > (uint32_t)(end - p)) {
        return;
    }
    p += vendor;
    if ((size_t)(end - p) < 4) {
        return;
    }
    uint32_t count = el_le32(p);
    p += 4;
    const uint8_t *entries = p;   /* 条目区起点（LANGUAGE 扫描不要改动它） */

    /* 1. LANGUAGE（可选）：Vorbis comment 没有逐条语言字段，用它判断中文优先 */
    char lang[16] = {0};
    {
        const uint8_t *q = entries;
        for (uint32_t i = 0; i < count && q + 4 <= end; i++) {
            uint32_t clen = el_le32(q);
            q += 4;
            if (clen > (uint32_t)(end - q)) {
                break;
            }
            const uint8_t *eq = memchr(q, '=', clen);
            if (eq != NULL && el_key_eq(q, (size_t)(eq - q), "LANGUAGE")) {
                size_t n = (size_t)(q + clen - (eq + 1));
                if (n > sizeof(lang) - 1) {
                    n = sizeof(lang) - 1;
                }
                memcpy(lang, eq + 1, n);
                lang[n] = '\0';
                while (n > 0 && (lang[n - 1] == ' ' || lang[n - 1] == '\r' ||
                                 lang[n - 1] == '\n' || lang[n - 1] == '\t')) {
                    lang[--n] = '\0';
                }
                break;
            }
            q += clen;
        }
    }

    /* 2. 按固定键顺序找歌词（同分时先出现的胜出，所以键顺序就是优先级） */
    for (size_t k = 0; k < EL_ARRAY_SIZE(keys); k++) {
        const uint8_t *q = entries;
        for (uint32_t i = 0; i < count && q + 4 <= end; i++) {
            uint32_t clen = el_le32(q);
            q += 4;
            if (clen > (uint32_t)(end - q)) {
                break;
            }
            const uint8_t *eq = memchr(q, '=', clen);
            if (eq != NULL && el_key_eq(q, (size_t)(eq - q), keys[k])) {
                const uint8_t *val = eq + 1;
                size_t vn = (size_t)(q + clen - val);
                el_text_t t;
                if (el_text_init(&t, EL_MAX_TEXT_BYTES)) {
                    el_text_put(&t, (const char *)val, vn);
                    int score = (el_has_time_tag(t.buf, t.len) ? 2 : 0) +
                                (el_lang_preferred(lang) ? 1 : 0);
                    char src[40];
                    snprintf(src, sizeof(src), "VORBIS:%s", keys[k]);
                    el_best_offer(best, &t, score, src);
                }
            }
            q += clen;
        }
    }
}

/* FLAC：跳过可选 ID3 前缀，遍历元数据块找 VORBIS_COMMENT(type=4) */
static void el_flac_scan(const char *path, el_best_t *best)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return;
    }
    uint8_t hdr[10];
    if (fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr) && memcmp(hdr, "ID3", 3) == 0) {
        uint32_t body = el_synchsafe32(hdr + 6);
        fseek(f, (long)(10 + body + ((hdr[5] & 0x10) ? 10 : 0)), SEEK_SET);
    } else {
        fseek(f, 0, SEEK_SET);
    }
    uint8_t magic[4];
    if (fread(magic, 1, sizeof(magic), f) != sizeof(magic) || memcmp(magic, "fLaC", 4) != 0) {
        fclose(f);
        return;
    }

    while (true) {
        uint8_t bh[4];
        if (fread(bh, 1, sizeof(bh), f) != sizeof(bh)) {
            break;
        }
        bool last = (bh[0] & 0x80) != 0;
        uint8_t type = bh[0] & 0x7F;
        uint32_t len = ((uint32_t)bh[1] << 16) | ((uint32_t)bh[2] << 8) | bh[3];

        if (type == 4 && len > 0 && len <= EL_MAX_BLOCK_BYTES) {
            uint8_t *blk = el_alloc(len);
            if (blk != NULL) {
                if (fread(blk, 1, len, f) == len) {
                    el_vorbis_comment(blk, len, best);
                }
                free(blk);
            }
        } else if (fseek(f, (long)len, SEEK_CUR) != 0) {
            break;
        }
        if (last) {
            break;
        }
    }
    fclose(f);
}

/* 可增长字节缓冲（OGG 的注释包可能跨页） */
typedef struct {
    uint8_t *buf;
    size_t   len;
    size_t   cap;
} el_blob_t;

static bool el_blob_append(el_blob_t *b, const uint8_t *data, size_t len)
{
    if (b->len + len > EL_MAX_BLOCK_BYTES) {
        return false;
    }
    if (b->len + len > b->cap) {
        size_t cap = (b->cap != 0) ? b->cap : 1024;
        while (cap < b->len + len) {
            cap *= 2;
        }
        if (cap > EL_MAX_BLOCK_BYTES) {
            cap = EL_MAX_BLOCK_BYTES;
        }
        uint8_t *nb = el_alloc(cap);
        if (nb == NULL) {
            return false;
        }
        if (b->buf != NULL) {
            memcpy(nb, b->buf, b->len);
            free(b->buf);
        }
        b->buf = nb;
        b->cap = cap;
    }
    memcpy(b->buf + b->len, data, len);
    b->len += len;
    return true;
}

/* OGG Vorbis：第 2 个包是注释头（"\x03vorbis" + vendor + comments） */
static void el_ogg_scan(const char *path, el_best_t *best)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return;
    }
    uint8_t *body = el_alloc(EL_OGG_PAGE_BODY);
    if (body == NULL) {
        fclose(f);
        return;
    }

    el_blob_t pkt = {0};
    uint32_t serial = 0;
    bool have_serial = false;
    int packet_index = 0;

    while (packet_index < 2) {
        uint8_t ph[27];
        if (fread(ph, 1, sizeof(ph), f) != sizeof(ph) || memcmp(ph, "OggS", 4) != 0) {
            break;
        }
        uint8_t nseg = ph[26];
        uint8_t lacing[255];
        if (fread(lacing, 1, nseg, f) != nseg) {
            break;
        }
        size_t body_len = 0;
        for (uint8_t i = 0; i < nseg; i++) {
            body_len += lacing[i];
        }
        if (body_len > EL_OGG_PAGE_BODY || fread(body, 1, body_len, f) != body_len) {
            break;
        }

        uint32_t s = el_le32(ph + 14);
        if (!have_serial) {
            have_serial = true;
            serial = s;
        }
        if (s != serial) {
            continue;   /* 其它逻辑流（如封面流）：跳过整页 */
        }

        size_t off = 0;
        for (uint8_t i = 0; i < nseg; i++) {
            uint8_t seg = lacing[i];
            if (!el_blob_append(&pkt, body + off, seg)) {
                goto done;
            }
            off += seg;
            if (seg < 255) {   /* 包结束 */
                if (packet_index == 1) {
                    if (pkt.len >= 7 && pkt.buf[0] == 3 && memcmp(pkt.buf + 1, "vorbis", 6) == 0) {
                        el_vorbis_comment(pkt.buf + 7, pkt.len - 7, best);
                    }
                    goto done;
                }
                packet_index++;
                pkt.len = 0;
            }
        }
    }

done:
    free(pkt.buf);
    free(body);
    fclose(f);
}

/* ------------------------------------------------------------------ */
/* WAV（RIFF 里的 "ID3 " chunk） / MP4（©lyr）                          */
/* ------------------------------------------------------------------ */

static void el_wav_scan(const char *path, el_best_t *best)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return;
    }
    uint8_t hdr[12];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr) ||
        (memcmp(hdr, "RIFF", 4) != 0 && memcmp(hdr, "RF64", 4) != 0) ||
        memcmp(hdr + 8, "WAVE", 4) != 0) {
        fclose(f);
        return;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return;
    }
    long fsize = ftell(f);
    long pos = 12;

    while (fsize > 0 && pos + 8 <= fsize) {
        uint8_t ch[8];
        if (fseek(f, pos, SEEK_SET) != 0 || fread(ch, 1, sizeof(ch), f) != sizeof(ch)) {
            break;
        }
        uint32_t sz = el_le32(ch + 4);
        long body = pos + 8;

        if (memcmp(ch, "ID3 ", 4) == 0 || memcmp(ch, "id3 ", 4) == 0) {
            /* WAV 的封面/歌词都塞在这个 ID3 chunk 里，与 MP3 共用一个扫描器 */
            if (sz != 0 && (long)sz <= fsize - body) {
                el_id3_scan(f, body, (long)sz, best);
            }
            break;
        }
        /* 块长度奇数时有一个填充字节；长度异常就停，避免死循环 */
        long next = body + (long)sz + (long)(sz & 1u);
        if (next <= pos) {
            break;
        }
        pos = next;
    }
    fclose(f);
}

#if CONFIG_AUDIO_ENABLE_AAC
static void el_mp4_scan(const char *path, el_best_t *best)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return;
    }
    char *txt = NULL;
    uint32_t n = 0;
    esp_err_t r = mp4_demux_find_lyrics(f, &txt, &n);
    fclose(f);
    if (r != ESP_OK || txt == NULL || n == 0) {
        free(txt);
        return;
    }
    el_text_t t;
    if (el_text_init(&t, EL_MAX_TEXT_BYTES)) {
        el_text_put(&t, txt, n);
        el_best_offer(best, &t, el_has_time_tag(t.buf, t.len) ? 2 : 0, "MP4:lyr");
    }
    free(txt);
}
#endif

/* ------------------------------------------------------------------ */
/* 对外接口                                                             */
/* ------------------------------------------------------------------ */

esp_err_t embedded_lyrics_find(const char *song_path, char **text_out,
                               size_t *size_out, char *source_out,
                               size_t source_size)
{
    if (song_path == NULL || text_out == NULL || size_out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *text_out = NULL;
    *size_out = 0;
    if (source_out != NULL && source_size > 0) {
        source_out[0] = '\0';
    }

    el_best_t best = { .score = -1 };
    const char *dot = strrchr(song_path, '.');
    if (dot != NULL) {
        if (strcasecmp(dot, ".mp3") == 0) {
            el_mp3_scan(song_path, &best);
        } else if (strcasecmp(dot, ".flac") == 0) {
            el_flac_scan(song_path, &best);
        } else if (strcasecmp(dot, ".ogg") == 0 || strcasecmp(dot, ".oga") == 0) {
            el_ogg_scan(song_path, &best);
        } else if (strcasecmp(dot, ".wav") == 0) {
            el_wav_scan(song_path, &best);
#if CONFIG_AUDIO_ENABLE_AAC
        } else if (strcasecmp(dot, ".m4a") == 0) {
            el_mp4_scan(song_path, &best);
#endif
        }
    }

    if (best.buf == NULL) {
        return ESP_ERR_NOT_FOUND;
    }
    *text_out = best.buf;
    *size_out = best.len;
    if (source_out != NULL && source_size > 0) {
        snprintf(source_out, source_size, "%s", best.source);
    }
    ESP_LOGI(TAG, "embedded lyrics: %s (%s, %u B)", song_path, best.source,
             (unsigned)best.len);
    return ESP_OK;
}
