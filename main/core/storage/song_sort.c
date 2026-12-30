// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#include "core/storage/song_sort.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <strings.h>

#include "core/storage/pinyin_initial_data.h"

/* 汉字码点范围（基本区 + 扩展 A）：区分"中文"分组用。
   ⚠ 分组和首字母是两件事：这个范围内的字都属于中文组，但只有 GB2312
     一级汉字查得到首字母（二级/生僻字按 27 排在本组最后）。 */
#define CJK_FIRST_CP   0x3400u
#define CJK_LAST_CP    0x9FFFu

/* 24 个 ASCII 大写字母 + 无首字母的哨兵（排在 'Z' 之后） */
#define PINYIN_NO_INITIAL  27u

/* 前导数字最多解析多少位：防止超长数字串溢出（超过按前 18 位比较） */
#define LEADING_NUMBER_MAX_DIGITS  18

/* ------------------------------------------------------------------ */
/* UTF-8 与分组                                                         */
/* ------------------------------------------------------------------ */

/* 解出首字符的码点；*len 返回该字符的字节数。
   非法/截断序列按单字节处理（码点 = 该字节），排序仍然稳定。 */
static uint32_t utf8_first_cp(const char *s, size_t *len)
{
    const unsigned char *p = (const unsigned char *)s;
    if (p[0] < 0x80u) {
        *len = 1;
        return p[0];
    }
    if ((p[0] & 0xE0u) == 0xC0u && (p[1] & 0xC0u) == 0x80u) {
        *len = 2;
        return ((uint32_t)(p[0] & 0x1Fu) << 6) | (uint32_t)(p[1] & 0x3Fu);
    }
    if ((p[0] & 0xF0u) == 0xE0u && (p[1] & 0xC0u) == 0x80u &&
        (p[2] & 0xC0u) == 0x80u) {
        *len = 3;
        return ((uint32_t)(p[0] & 0x0Fu) << 12) |
               ((uint32_t)(p[1] & 0x3Fu) << 6) | (uint32_t)(p[2] & 0x3Fu);
    }
    if ((p[0] & 0xF8u) == 0xF0u && (p[1] & 0xC0u) == 0x80u &&
        (p[2] & 0xC0u) == 0x80u && (p[3] & 0xC0u) == 0x80u) {
        *len = 4;
        return ((uint32_t)(p[0] & 0x07u) << 18) |
               ((uint32_t)(p[1] & 0x3Fu) << 12) |
               ((uint32_t)(p[2] & 0x3Fu) << 6) | (uint32_t)(p[3] & 0x3Fu);
    }
    *len = 1;
    return p[0];
}

/* 跳过前导空格/制表符：分组只看第一个"实义"字符 */
static const char *skip_blanks(const char *s)
{
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    return s;
}

static bool cp_is_cjk(uint32_t cp)
{
    return cp >= CJK_FIRST_CP && cp <= CJK_LAST_CP;
}

char song_sort_pinyin_initial(uint32_t cp)
{
    if (cp < PINYIN_TABLE_FIRST_CP || cp > PINYIN_TABLE_LAST_CP) {
        return 0;
    }
    const uint8_t v = PINYIN_TABLE[cp - PINYIN_TABLE_FIRST_CP];
    return (v != 0) ? (char)('A' + v - 1) : 0;
}

song_sort_group_t song_sort_group_of(const char *name)
{
    if (name == NULL) {
        return SONG_SORT_GROUP_OTHER;
    }
    const char *s = skip_blanks(name);
    if (s[0] == '\0') {
        return SONG_SORT_GROUP_OTHER;
    }
    size_t n = 0;
    const uint32_t cp = utf8_first_cp(s, &n);
    if (cp >= '0' && cp <= '9') {
        return SONG_SORT_GROUP_DIGIT;
    }
    if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) {
        return SONG_SORT_GROUP_LATIN;
    }
    if (cp_is_cjk(cp)) {
        return SONG_SORT_GROUP_CJK;
    }
    (void)n;
    return SONG_SORT_GROUP_OTHER;
}

/* ------------------------------------------------------------------ */
/* 比较                                                                 */
/* ------------------------------------------------------------------ */

/* 名称开头的数字串转数值（任意长度不会溢出：最多取 18 位，其余忽略） */
static uint64_t leading_number(const char *s)
{
    uint64_t v = 0;
    int digits = 0;
    while (*s >= '0' && *s <= '9') {
        if (digits < LEADING_NUMBER_MAX_DIGITS) {
            v = v * 10u + (uint64_t)(*s - '0');
            digits++;
        }
        s++;
    }
    return v;
}

/* 排序主键：数字 0；A-Z 1..26（英文首字母与汉字拼音首字母合并成同一组）；
   查不到拼音首字母的生僻汉字 27；其它符号 28。 */
static uint32_t sort_primary_rank(const char *s)
{
    size_t n = 0;
    const uint32_t cp = utf8_first_cp(s, &n);
    (void)n;
    if (cp >= '0' && cp <= '9') {
        return 0u;
    }
    if (cp >= 'A' && cp <= 'Z') {
        return (uint32_t)(cp - 'A' + 1);
    }
    if (cp >= 'a' && cp <= 'z') {
        return (uint32_t)(cp - 'a' + 1);
    }
    if (cp_is_cjk(cp)) {
        const char ini = song_sort_pinyin_initial(cp);
        if (ini != 0) {
            return (uint32_t)(ini - 'A' + 1);
        }
        return PINYIN_NO_INITIAL;
    }
    return PINYIN_NO_INITIAL + 1u;
}

int song_sort_name_compare(const char *a, const char *b)
{
    if (a == b) {
        return 0;
    }
    if (a == NULL) {
        return -1;
    }
    if (b == NULL) {
        return 1;
    }

    const char *sa = skip_blanks(a);
    const char *sb = skip_blanks(b);

    /* 1. 主键：数字 → A-Z（英文首字母与汉字拼音首字母合并排序）→ 生僻汉字 → 其它 */
    const uint32_t ra = sort_primary_rank(sa);
    const uint32_t rb = sort_primary_rank(sb);
    if (ra != rb) {
        return (ra < rb) ? -1 : 1;
    }

    /* 2. 数字组内按数值大小（"2" 排在 "10" 前） */
    if (ra == 0u) {
        const uint64_t na = leading_number(sa);
        const uint64_t nb = leading_number(sb);
        if (na != nb) {
            return (na < nb) ? -1 : 1;
        }
    }

    /* 3. 同一主键内按名称比较：先大小写不敏感，再按原文保证结果确定
          （UTF-8 字节序 == 码点序）。ASCII 字节小于 UTF-8 多字节，
          同一字母下英文自然排在汉字之前。 */
    int c = strcasecmp(sa, sb);
    if (c != 0) {
        return (c < 0) ? -1 : 1;
    }
    c = strcmp(a, b);
    return (c < 0) ? -1 : ((c > 0) ? 1 : 0);
}

int song_sort_name_qsort(const void *a, const void *b)
{
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return song_sort_name_compare(sa, sb);
}
