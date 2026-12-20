// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 深调用回调：在 deep_worker 大栈任务上下文中执行 */
typedef void (*deep_worker_fn_t)(void *arg);

/**
 * @brief 初始化深路径执行器（常驻大栈任务，固定 Core0）
 *
 * 创建"deep_worker"任务（栈 8KB、优先级 6）+ 请求/完成信号量与投递互斥锁。
 * 必须在任何 deep_worker_call() 之前调用（app_main 早期）。
 *
 * ⚠ 必须在**开机早期**调用（`app_main` 里 config_store 之后、硬件初始化之前）：
 * 内部 RAM 在开机末期高度碎片化（最大连续块约 8.6KB），8KB 内部栈此时才
 * 稳；曾把它放在 boot_flow 之后并把栈加到 12KB，导致 xTaskCreatePinnedToCore
 * 静默失败（当时未检查返回值）→ 任务根本不存在 → 每次深调用都等满 5s 超时，
 * 表现为"按键息屏/亮屏延迟 5 秒"。
 *
 * 背景：息屏/亮屏（esp_pm_configure + AMOLED 重新初始化 + lv_refr_now
 * 全屏重刷）与关机（停外设 + LVGL 提示渲染 + 写 AXP2101 `0x10[0]=1` 真断电）的调用链很深，
 * 历史上导致 button/power_service/fake_shutdown 等任务各自加大栈（8KB），
 * 内部 RAM 被多份重复大栈吃紧。本模块把这些深链收敛到唯一一个常驻大栈
 * 任务：业务任务调用 deep_worker_call() 只做"投递 + 等待完成"（浅调用），
 * 自身栈可按需收紧。
 */
void deep_worker_init(void);

/**
 * @brief 投递一个深调用并等待其完成（同步）
 *
 * fn 在 deep_worker 任务上下文执行（栈 8KB），返回时 fn 已执行完毕。
 * 多个调用方可安全并发调用：内部互斥锁保证请求串行排队，一次只执行一个。
 *
 * ⚠ 约定：
 * - fn 内禁止再调用 deep_worker_call()（会持锁等待自身，死锁）；
 * - 调用方不要在持有 lvgl_port_lock() 时调用本函数——fn 内部通常会
 *   自行获取 LVGL 锁，调用方持锁等待会与 fn 互等（死锁）。
 *
 * @param fn  深调用回调（非空）
 * @param arg 透传给 fn 的参数
 * @return true 执行完成；false 未初始化/参数非法/超时（5s，executor 卡死兜底）
 */
bool deep_worker_call(deep_worker_fn_t fn, void *arg);

/**
 * @brief 同 deep_worker_call，但自定义等待上限（ms；0 = 用默认 5s）
 *
 * 用途：关机链最坏约 4.4s（停播 1s + 音频 0.2s + SD/NVS + 提示补时 0.5s +
 * 断电等待 2.5s），与默认 5s 贴得太近，NVS/SD 稍慢就"超时但其实还在跑"。
 * 关机/进充电界面这类不可重入的链用 15s 放宽（见
 * ideas_and_exps/LVGL_SUSPEND_LOCK_DEADLOCK.md §3.5 方案 D）。
 *
 * ⚠ 超时返回 false 只代表"没等到完成"，不代表 fn 没执行——不可重入的动作
 * 必须用 busy 标志自己防重入，不能只靠返回值判断。
 */
bool deep_worker_call_timeout(deep_worker_fn_t fn, void *arg, uint32_t timeout_ms);

/**
 * @brief 执行器任务是否已成功创建（诊断用）
 *
 * false 表示 deep_worker_init() 时内部 RAM 不足、任务没建起来 —— 此时所有
 * 深调用都会立刻返回 false 并由调用方"就地兜底"，是"息屏/关机死锁"调查里
 * 必须首先排除的前提（quickconfig POWER_TRACE 每 2s 打印一次）。
 */
bool deep_worker_is_available(void);

/**
 * @brief 执行器当前是否正在执行 fn（诊断用）
 *
 * 卡在 lvgl_port_lock() 等锁时这里会一直为 true，且后面的 deep_worker_call
 * 全部 5s 超时 —— 用来区分"执行器忙"与"执行器已卡死"。
 */
bool deep_worker_is_busy(void);

#ifdef __cplusplus
}
#endif
