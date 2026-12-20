// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file sound_preset_popup.h
 * @brief 「音效方案」弹窗（播放设置页九宫格第 5 格，移植自 QYOS，参数与
 *        QYOS 2.0.0 复核一致）
 *
 * 三个内置方案，点一下立即生效并持久化（QYOS 文案「点按立即生效」
 * 「只改听感，不动硬件」）：
 *   原声直出 / 润泽人声 / 古典交响
 *
 * 与 EQ 格子（.eq 文件预设）互斥：选内置方案会清掉 .eq 选择，反之亦然；
 * 「原声直出」= 关掉全部滤波（直通）。
 * 参数与 QYOS 原表的对应关系见 core/hardware/audio/sound_preset.h 与
 * ideas_and_exps/QYOS_AUDIO_PORT.md。
 *
 * 样式与 ui/eq_popup.c 一致（380 宽深灰面板 + 52 高行 + 当前项黄色高亮）。
 */

/** @brief 打开/关闭弹窗（调用方须持 LVGL 锁） */
void sound_preset_popup_toggle(void);

/** @brief 关闭弹窗（若显示） */
void sound_preset_popup_hide(void);

#ifdef __cplusplus
}
#endif
