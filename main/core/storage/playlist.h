#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/storage/playlist_format.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 播放列表读取/解析 API（基于 pldata 缓冲的只读指针访问）
 *
 * 2026-11-16 起播放列表数据存于 SD 卡缓存文件 `/sdcard/.ecov/pldata.bin`，
 * 开机由 pldata_init() 整块读进 PSRAM；这里拿到基址后按 PLST 格式解析，
 * 提供目录 / 歌曲 / 字符串的只读访问（不复制数据，只算指针偏移）。
 *
 * 典型用法：
 * @code
 *   if (playlist_init() == ESP_OK) {
 *       for (i < playlist_dir_count()) { ... playlist_dir_at(i) ... }
 *       for (i < playlist_song_count()) {
 *           char path[512];
 *           playlist_build_path(i, path, sizeof(path)); // "/sdcard/..."
 *       }
 *   }
 * @endcode
 */

/**
 * @brief 初始化播放列表（校验有效 + 内存映射 + 解析各分区指针）
 *
 * @return ESP_OK 成功；分区无效 / 未保存 / magic 不符返回错误码
 */
esp_err_t playlist_init(void);

/** @brief 释放播放列表映射（可重复调用） */
void playlist_deinit(void);

/** @brief 目录条目总数 */
uint32_t playlist_dir_count(void);

/** @brief 歌曲总数（= 最后一个目录的 song_start + song_count，无目录时为 0） */
uint32_t playlist_song_count(void);

/**
 * @brief 判断目录/歌单条目是否是 .pl 文本歌单（只看名字后缀，忽略大小写）
 *
 * 扫描器为每个 .pl 文件建一个"歌单目录"，其歌曲是**对文件夹歌曲的引用**，
 * 与文件夹目录里的歌曲条目重复，统计曲库规模时需排除。
 */
bool playlist_dir_is_pl(const char *name);

/**
 * @brief 歌曲总数（**不含歌单目录**，即只统计文件夹里的歌曲）
 *
 * 目录区里文件夹目录与歌单目录是**交错**的（每个目录先写本目录的 .pl 歌单
 * 条目、再写本目录的音频文件条目），故不能只取最后一个目录的终点，需逐
 * 目录累加（排除 .pl 歌单目录）。目录数 ≤ 5457、每项仅一次后缀比较，
 * 单次调用开销很小；用于设置菜单显示曲库规模。
 *
 * @return 非歌单目录的歌曲条目总数；未加载播放列表时为 0
 */
uint32_t playlist_song_count_excluding_pl(void);

/** @brief 取第 i 个目录条目（i < playlist_dir_count()） */
const playlist_dir_entry_t *playlist_dir_at(uint32_t i);

/** @brief 取第 i 首歌曲条目（i < playlist_song_count()） */
const playlist_song_entry_t *playlist_song_at(uint32_t i);

/** @brief 取字符串池中索引为 idx 的 null-terminated 字符串 */
const char *playlist_get_string(uint32_t idx);

/**
 * @brief 生成歌曲显示用名称：去掉常见音频扩展名（仅显示用，不改播放列表数据）
 *
 * 去掉的后缀（大小写不敏感）：mp3 / flac / ogg / wav / m4a / aac。
 * 输入为空或后缀不在列表里时原样复制（超长截断）。
 *
 * @param name     原始名称（歌曲文件名或 .npd 标题）
 * @param buf      输出缓冲
 * @param buf_size 缓冲大小
 */
void playlist_song_display_name(const char *name, char *buf, size_t buf_size);

/**
 * @brief 构造第 song_idx 首歌曲的完整播放路径（含 /sdcard 前缀）
 *
 * @param song_idx 歌曲下标
 * @param buf      输出缓冲
 * @param buf_size 缓冲大小
 * @return 写入的字节数（不含结尾 '\0'）
 */
size_t playlist_build_path(uint32_t song_idx, char *buf, size_t buf_size);

#ifdef __cplusplus
}
#endif
