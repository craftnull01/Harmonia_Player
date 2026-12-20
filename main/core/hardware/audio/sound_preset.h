// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "core/hardware/audio/eq.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file sound_preset.h
 * @brief 内置「音效方案」（移植自 QYOS fw 1.6.4 的 3 个预设）
 *
 * QYOS 的「音效方案」是纯软件 DSP 预设（UI 原文「只改听感，不动硬件」），
 * 出厂三档：
 *   0 原声直出  —— 直通，不动任何滤波器
 *   1 润泽人声  —— 人声凸出、低频略抬、极高频收敛
 *   2 古典交响  —— 低频与中频整体抬升、高频轻微收敛
 *
 * 本移植把 QYOS 的 12 段参数均衡（数据表在 .rodata：每段
 * {类型, 频率Hz, 增益dB, Q}，类型 0=峰值 1=低架 2=高架 3=高通）压到本项目
 * 10 段 PeakEQ 能表达的范围：
 *   - 18Hz 高通（类型 3）丢弃：本项目 EQ 只支持峰值滤波器，且该段在听感上
 *     只是去直流/超低频隆隆声；
 *   - 低架/高架（类型 1/2）用同频点、Q 略提高的峰值滤波器近似；
 *   - 12 段里增益绝对值最小的两段丢弃（±0.4dB 以内，听不出来）。
 * 原表与近似映射见 ideas_and_exps/QYOS_AUDIO_PORT.md。
 *
 * 与 .eq 文件预设的关系（互斥）：
 *   - 选内置方案 → 清空 .eq 选择（config_store_set_eq(NULL, NULL)）；
 *   - 选 .eq 文件 → 清空内置方案（config_store_set_sound_preset(NONE)）。
 * 两者都不选 = 无 EQ（直通）。
 */

/** 「没有选内置方案」的哨兵值（config_store 里存的原始值） */
#define SOUND_PRESET_NONE   0xFFu

/** 内置方案数量（不含「无」） */
#define SOUND_PRESET_COUNT  3

/**
 * @brief 取第 idx 个内置方案的名称（0=原声直出 1=润泽人声 2=古典交响）
 *
 * 越界返回 NULL。
 */
const char *sound_preset_name(uint8_t idx);

/**
 * @brief 取第 idx 个内置方案的 EQ 参数
 *
 * 「原声直出」返回 band_count = 0 的预设（= 直通），调用方拿到后直接
 * eq_apply() 即可，不需要特判。
 */

/**
 * @brief 应用第 idx 个内置方案（播放中调用安全，eq_apply 内部走临界区）
 *
 * 只改 DSP，不碰 CS43131 寄存器。越界返回 ESP_ERR_INVALID_ARG。
 */
esp_err_t sound_preset_apply(uint8_t idx);

/**
 * @brief 按 NVS 里保存的选择恢复（开机调用；SOUND_PRESET_NONE 时不做任何事）
 */
void sound_preset_restore(void);

#ifdef __cplusplus
}
#endif
