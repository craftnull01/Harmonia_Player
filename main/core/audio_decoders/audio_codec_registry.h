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
 * @brief 音频解码统一门面（解码器注册表）
 *
 * 对外只有「按路径打开 → 反复读 float32 交织帧 → seek → 关闭」这几个动作，
 * 具体格式在 audio_codec_registry.c 内部用**静态注册表**登记（每格式一个
 * 操作表 ops），调用方（目前只有播放任务 mp3_player）不需要知道格式差异。
 *
 * 已注册的格式与实现：
 *
 * | 扩展名        | 解码实现                                   | 备注 |
 * |---------------|--------------------------------------------|------|
 * | `.mp3`        | minimp3（`mp3dec_ex` 文件流，128KB IO 缓冲） | 无 Xing 头时按首帧码率估算时长 |
 * | `.flac`       | dr_flac（自定义 read/seek/tell 回调）        | 输出 s32，÷2^31 归一化（24bit 无损） |
 * | `.ogg`        | Tremor / libvorbisidec（定点，仅 Vorbis）    | 1MB PSRAM arena；`OV_HOLE` 最多跳 8 次 |
 * | `.wav`        | 自研 `wav_decoder`（RIFF 解析 + 位宽转换）   | PCM 8/16/24/32 + IEEE float32 |
 * | `.m4a` / `.aac` | libhelix-aac（AAC-LC）+ 自研 MP4/ADTS 解析 | 仅 `CONFIG_AUDIO_ENABLE_AAC=y` 时注册 |
 *
 * 输出统一为**交织 float32 归一化**（±1.0）：MP3/OGG/AAC 由 int16 ÷2^15、
 * FLAC 由 s32 ÷2^31、WAV 按位宽归一化（8bit ÷128、16bit ÷2^15、24bit ÷2^23、
 * 32bit ÷2^31），float 原样裁剪到 [-1,1]。归一化在**各格式包装层**完成，
 * 门面层不再做位深转换。
 *
 * 各格式的详细支持范围（WAV 的 EXTENSIBLE/float、AAC 的 AOT/采样率白名单、
 * OGG 仅 Vorbis 等）见对应单元的头注释与 `ideas_and_exps/MULTI_FORMAT_AUDIO.md`。
 *
 * 新增一个格式只需要三步：
 *   1. 写一个 `audio_codec_ops_t`（open/read/seek/close，read 直接吐 float32）；
 *   2. 在 audio_codec_registry.c 的 `s_registry[]` 里加一行；
 *   3. 需要 Kconfig 裁剪就加 `#if`，需要新组件就进根 CMakeLists 白名单。
 */

typedef struct audio_codec audio_codec_t;

/**
 * @brief 按扩展名选解码器、打开文件并创建流式解码器（不整文件读入内存）
 *
 * 只认注册表里登记的扩展名（大小写不敏感）；不在表里一律报"不支持的音频格式"，
 * 不会去嗅探文件内容。各解码器自己校验容器/码流参数，失败时写中文原因。
 *
 * @param path    文件路径
 * @param err     失败原因输出（可为 NULL）
 * @param err_len 输出缓冲长度
 * @return 解码器句柄；失败返回 NULL（err 里有中文原因）
 */
audio_codec_t *audio_codec_open(const char *path, char *err, size_t err_len);

/**
 * @brief 读取交织 float32 归一化样本（±1.0）
 *
 * @param out        输出缓冲（至少 max_frames * channels 个 float）
 * @param max_frames 最大帧数；**上限 512**（各格式的中转缓冲按此分配，
 *                   更大的请求会被静默截断，调用方应自己分块）
 * @return 实际帧数；0 表示文件结束；-1 表示错误（坏帧/内存不足）
 *
 * @note 单声道数据保持 1 个样本/帧，由调用方决定是否复制成双声道。
 */
int audio_codec_read(audio_codec_t *c, float *out, int max_frames);

/**
 * @brief 跳转到指定秒数
 *
 * MP3/FLAC/OGG/WAV/AAC 均支持；MP3 首次 seek 可能扫描建索引，
 * m4a 精确到 sample、ADTS 按帧比例粗定位 + 重同步（误差 ≤ 1 帧）。
 * 越界秒数由各实现自己钳制。
 */
esp_err_t audio_codec_seek(audio_codec_t *c, uint32_t seconds);

/** @brief 采样率（Hz）；dec 为 NULL 时返回 0 */
uint32_t audio_codec_sample_rate(const audio_codec_t *c);

/** @brief 声道数（1/2）；dec 为 NULL 时返回 0 */
uint32_t audio_codec_channels(const audio_codec_t *c);

/** @brief 原始音频位深（bit；MP3/OGG/AAC 为解码输出 16bit，WAV/FLAC 按流信息） */
uint32_t audio_codec_bits_per_sample(const audio_codec_t *c);

/** @brief 总 PCM 帧数（时长 = total_frames / sample_rate）；未知时为 0 */
uint64_t audio_codec_total_frames(const audio_codec_t *c);

/** @brief 关闭并释放（安全；c 可为 NULL） */
void audio_codec_close(audio_codec_t *c);

#ifdef __cplusplus
}
#endif
