#pragma once

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file boot_guide.h
 * @brief 首次开机引导页「快速入门说明」（FUTURE_PLAN 第 61 点）
 *
 * 位置：**开机流程内部**（ui/boot_flow.c），不是主界面之上的弹窗。
 * 播放列表检查/扫描通过后，boot_flow 先显示本页；只有用户点「关闭」或
 * 「不再提示」之后，才真正：
 *   1. `player_controller_init()`（开始播放）
 *   2. `app_ui_create()`（创建主界面）
 *
 * 因此引导页显示期间**不会**进主界面、也不会开始播放。
 *
 * 交互约定：
 * - 「关闭」：只关闭本次引导，下次开机仍会显示；
 * - 「不再提示」：调用方负责把 `guideoff` 写进 NVS，以后开机直接进主界面。
 *
 * ⚠ 本模块只创建 LVGL 对象，不删除父容器、不写 NVS、不切屏：
 *   调用方在 `on_done` 回调里决定后续流程（boot_flow 会删除整屏开机 UI 并
 *   创建主界面）。因此必须持有 LVGL 锁（或处于 LVGL 任务/事件回调）调用。
 */
typedef void (*boot_guide_done_cb_t)(bool never_show);

/**
 * @brief 在 parent（通常是 boot_flow 的全屏黑色根容器）里创建引导页
 *
 * @param parent     父容器（建议整屏 460×460、不透明黑底）
 * @param on_done    用户点按钮后的回调；参数 true = 「不再提示」
 *                   （持久化由调用方负责）。回调里可以删除 parent 并切屏。
 */
void boot_guide_show(lv_obj_t *parent, boot_guide_done_cb_t on_done);

#ifdef __cplusplus
}
#endif
