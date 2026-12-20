#pragma once

#include <stdint.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file clock_display.h
 * @brief 顶部时钟文本的集中显示管理（状态栏 / 下拉控制中心顶部共用）
 *
 * 下拉通知栏顶部左侧显示时间文本，收在本模块里：
 *
 *   - 挂载：创建好 label 后调用 clock_display_attach(label)（可挂多个，
 *     模块把同一份文本写给所有已挂 label；label 被删除时自动摘除）；
 *   - 刷新：模块自带 1 秒 lv_timer，时间文本由它统一刷新（12/24 小时制
 *     来自 config_store），调用方不必再各建一个 1 秒定时器；
 *
 * ⚠ 所有接口必须在 LVGL 任务上下文（持有 LVGL 锁）调用。
 * ⚠ 定时器在第一个 label 挂上时创建，之后常驻。
 */

/** @brief 挂载一个用于显示时间的 label（同一 label 重复挂载会被忽略） */
void clock_display_attach(lv_obj_t *label);

#ifdef __cplusplus
}
#endif
