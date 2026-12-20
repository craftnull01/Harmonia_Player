// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file song_sort.h
 * @brief 曲库条目（目录 / 歌曲 / .pl 歌单）的排序规则
 *
 * 2026-12-13 按用户要求改为「数字 → 字母 → 中文（按拼音首字母）→ 其它」：
 *
 *   1. **数字**（首字符是 0~9）：按前导数字的**数值**排（"2" 在 "10" 前面），
 *      数值相同再按名称比较；
 *   2. **字母**（首字符 A~Z / a~z）：大小写不敏感地按字母排；
 *   3. **中文**（首字符是汉字）：按**拼音首字母** A~Z 分组，同一首字母内按
 *      码点（UTF-8 字节序）排；首字母来自 GB2312 一级汉字表（3754 字，
 *      见 pinyin_initial_data.h），二级/生僻字没有首字母，排在 Z 之后；
 *   4. **其它**（标点、符号、全角字符等）：最后，按名称比较。
 *
 * 排序只影响扫描时写入播放列表的顺序（扫描结果缓存在
 * `/sdcard/.ecov/pldata.bin`），改规则后需要重新扫描才会生效——
 * playlist_store 的 version 已随之递增，旧缓存会被判为无效并提示重扫。
 */

/** 名称首字符分组（数字 < 字母 < 中文 < 其它） */
typedef enum {
    SONG_SORT_GROUP_DIGIT = 0,   /* 0~9 开头 */
    SONG_SORT_GROUP_LATIN = 1,   /* A~Z / a~z 开头 */
    SONG_SORT_GROUP_CJK   = 2,   /* 汉字开头（含没有拼音首字母的生僻字） */
    SONG_SORT_GROUP_OTHER = 3,   /* 标点、符号、全角字符等 */
} song_sort_group_t;

/**
 * @brief 直接比较两个名称（跳过前导空格后判断分组）
 *
 * @return <0 / 0 / >0，与 strcmp 同义
 */
int song_sort_name_compare(const char *a, const char *b);

/**
 * @brief qsort 比较器（元素类型为 `char *const *`）
 *
 * 供 playlist_builder.c 排序文件名数组使用。
 */
int song_sort_name_qsort(const void *a, const void *b);

/** @brief 名称首字符所属分组（跳过前导空格；空串/非法 UTF-8 归到 OTHER） */
song_sort_group_t song_sort_group_of(const char *name);

/**
 * @brief 单个码点的拼音首字母
 *
 * @param cp Unicode 码点
 * @return 'A'..'Z'；非 GB2312 一级汉字 / 无拼音数据返回 0
 */
char song_sort_pinyin_initial(uint32_t cp);

#ifdef __cplusplus
}
#endif
