#pragma once

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file status_bar.h
 * @brief 顶部状态栏（播放器主界面 与 「安全飞地」页共用）
 *
 * 2026-12-15 起只保留中间页面名（左上角时间、右上角电量已按用户要求删除；
 * 时间/电量在下拉控制中心顶部显示）。
 *
 * ⚠ 全进程**只有一个**状态栏实例（两处调用是运行期互斥的两个运行域分支）。
 * ⚠ 状态栏创建在 tabview 之后（绘制在其上），下拉控制中心的手势事件由
 *   ui/notification_panel.c 用 `ui_status_bar_get()` 拿到的句柄挂载。
 * ⚠ 全部接口须在 LVGL 任务/持锁上下文调用。
 */

/** 状态栏背景半透明度（75% ≈ 191/255，LVGL 无预定义档）：播放页封面隐约透出 */
#define UI_STATUS_BAR_BG_OPA  ((lv_opa_t)191)

/**
 * @brief 创建状态栏并挂到指定父容器
 * @param parent        父容器（播放器传 lv_scr_act()；安全飞地页传自己的全屏根，
 *                      这样"整体前置"时状态栏不会被页面盖住）
 * @param initial_title 中间显示的页面名（之后用 ui_status_bar_set_title 更新）
 * @return 状态栏容器句柄（挂手势事件用；也可用 ui_status_bar_get 取）
 */
lv_obj_t *ui_status_bar_create(lv_obj_t *parent, const char *initial_title);

/** @brief 状态栏句柄（未创建为 NULL） */

/**
 * @brief 更新中间页面名
 * @param title 不能超过 4 个汉字的观感区间（超长会与两侧内容挤在一起）
 */
void ui_status_bar_set_title(const char *title);

/**
 * @brief 整体显隐（沉浸式封面用：隐藏时背景全透明、页面名 label 隐藏，
 *        但**保留对象与事件**，以便全屏封面时仍能下拉控制中心）
 */
void ui_status_bar_set_ui_visible(bool visible);

/**
 * @brief 设置状态栏背景透明度
 * @param opa       目标透明度（UI_STATUS_BAR_BG_OPA = 半透明，LV_OPA_COVER = 纯黑）
 * @param animated  true = 300ms 渐变（与播放页封面渐显同步）
 */
void ui_status_bar_set_bg_opa(lv_opa_t opa, bool animated);

#ifdef __cplusplus
}
#endif
