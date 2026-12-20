// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#pragma once

/*
 * 开机时间线探针（quickconfig BOOT_TRACE，默认关）
 *
 * 用途：给"从复位到亮屏、从亮屏到主界面"的每个阶段打一条带**微秒级时间戳**
 * 的日志，并给出相邻阶段的耗时差（Δ）。ESP_LOG 自带的时间戳只有毫秒且会被
 * 串口阻塞（115200 下一条 INFO 约 5~10ms）污染，这里用 esp_timer_get_time()
 * 取时间、只在关键阶段打一行，便于 A/B 对比优化前后。
 *
 * 判读：
 *   · `t=` 是**芯片复位后**的时间（esp_timer 从 systimer 计数，0 ≈ 复位）；
 *   · `Δ` 是距上一条 BOOTT 日志的间隔，串口打印本身也含在 Δ 里（一条约 5ms），
 *     所以 Δ 略大于真实耗时，但各阶段之间的**相对大小**是准的；
 *   · `SPLASH_LIT` = 开机封面的首帧已提交且亮度已置位；
 *     `MAIN_UI_LIT` = 主界面首帧已提交且亮度已恢复；
 *     `app-started` 会再打一条汇总（reset→splash / splash→main / total）。
 *
 * 关闭时所有宏退化为空语句，调用点不需要 #if 包裹。
 */

#include <stdint.h>

/* quickconfig 头文件只在 `idfc build -qc ...` 的构建里生成；直接 idf.py 构建
   或普通构建时用 __has_include 兜住。 */
#if defined(__has_include)
#  if __has_include("idfc_quickconfig.h")
#    include "idfc_quickconfig.h"
#  endif
#endif
#ifndef QCONF_BOOT_TRACE
#define QCONF_BOOT_TRACE 0
#endif

#ifdef __cplusplus
extern "C" {
#endif

#if QCONF_BOOT_TRACE

/* 打一条阶段标记（name 建议全大写/短横线，便于 grep） */
void boot_trace_mark(const char *name);

/* 打印本次开机的汇总（reset→splash、splash→main、total）；
   缺任何一个里程碑时对应项打印 -1。 */
void boot_trace_summary(void);

/* 仅记录里程碑、不打印（供不希望多打一行的位置使用） */
void boot_trace_note(const char *name);

#else /* !QCONF_BOOT_TRACE */

#define boot_trace_mark(name)      ((void)0)
#define boot_trace_summary()       ((void)0)
#define boot_trace_note(name)      ((void)0)

#endif /* QCONF_BOOT_TRACE */

#ifdef __cplusplus
}
#endif
