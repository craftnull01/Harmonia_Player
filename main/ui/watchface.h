// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#pragma once

#include <stdbool.h>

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
 * - 点击时钟画面只在标准作战态与初号机觉醒态之间切换；低电量（<20%）
 *   自动强制为紧急事态，电量恢复后回到所选主题；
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

/** @brief 当前唤醒态选择：false=标准作战，true=初号机觉醒（低电紧急态不受影响） */
bool watchface_get_awake_style(void);

/** @brief 设置唤醒态选择；设置页和锁屏点击共用，立即在当前表盘生效（LVGL 任务调用） */
void watchface_set_awake_style(bool awakening);

#ifdef __cplusplus
}
#endif
