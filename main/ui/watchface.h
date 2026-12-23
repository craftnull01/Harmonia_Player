// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file watchface.h
 * @brief EVA 风格时钟表盘（锁定屏）
 *
 * 行为：
 * - 无操作超时后自动进入（由 power_service 触发回调），也可点击
 *   播放设置页九宫格第 6 格「时钟」立即进入；
 * - 进入后即为「锁屏」：时钟界面显示时单键不再响应（上键长按关机除外），
 *   上键 + 下键同时按下直接回到正常亮屏界面并解锁（黑屏时先亮屏再解锁）；
 * - 时钟持续显示：正常 15 分钟、暂停播放时 10 分钟后自动熄屏，但保持锁屏
 *   状态（不解锁）；按键操作会重置显示倒计时，单击屏幕只切换主题不重置；
 * - 待机风格有黑胶唱机、标准作战、初号机觉醒三档，设置页可任选；点击时钟
 *   画面只在标准作战与初号机觉醒间切换，黑胶唱机固定不参与轮换；
 *   低电量（<20%）自动强制为紧急事态，电量恢复后回到所选风格；
 * - 底部波形由 QMI8658 加速度计合加速度高通后的变化量驱动，右侧
 *   百分比与晃动强度同步变化。
 *
 * ⚠ 本模块所有 LVGL 操作都在自己的 50ms lv_timer（LVGL 任务上下文）
 *   里完成；对外接口只设置 volatile 请求标志，任何任务可调用。
 */

/** @brief 创建表盘（隐藏状态）并启动周期定时器；由 app_ui_create 调用 */
void watchface_create(void);

/** @brief 请求进入表盘并锁定（超时回调/九宫格「时钟」按钮，任意线程） */
void watchface_request_lock(void);

/** @brief 请求解锁并关闭表盘（双键，任意线程） */
void watchface_request_unlock(void);

/** @brief 锁屏期间有按键操作，重置显示倒计时（任意线程） */
void watchface_note_activity(void);

/** @brief 当前是否处于表盘锁屏状态（不论屏幕亮/灭） */
bool watchface_is_locked(void);

/** 待机时钟风格（设置列表顺序）：0=黑胶唱机，1=标准作战，2=初号机觉醒。 */
typedef enum {
    WATCHFACE_STYLE_STANDBY = 0,
    WATCHFACE_STYLE_NORMAL = 1,
    WATCHFACE_STYLE_AWAKENING = 2,
    WATCHFACE_STYLE_COUNT = 3,
} watchface_style_t;

/** @brief 当前用户选择的待机时钟风格（低电紧急态不受影响） */
uint8_t watchface_get_style(void);

/** @brief 设置待机时钟风格；设置页和锁屏点击共用，立即在当前表盘生效（LVGL 任务调用） */
void watchface_set_style(uint8_t style);

/** @brief 旧版两态兼容接口：false=标准作战，true=初号机觉醒 */
bool watchface_get_awake_style(void);

/** @brief 旧版两态兼容接口 */
void watchface_set_awake_style(bool awakening);

#ifdef __cplusplus
}
#endif
