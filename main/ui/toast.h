#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file toast.h
 * @brief 全局 Toast 提示（类 Android，见 ideas_and_exps/FUTURE_PLAN.md 第 13 点）
 *
 * Harmonia 统一的短暂消息条：黑底白字、小圆角，固定显示 2 秒后渐隐。
 * 若显示期间有新的请求到达，则直接更新文字并重新计时（不重复弹出）。
 *
 * 特性：
 *   - 挂在 lv_layer_top()（LVGL 系统顶层）：位于主界面/全屏设置菜单/通知栏
 *     等一切普通对象之上，图层最高；
 *   - 不接受点击事件：清除 CLICKABLE 后命中测试直接放行，Toast 区域内的
 *     触摸会落到下层控件，不挡操作；
 *   - 文本内部复制到模块内静态缓冲，调用方可使用栈上临时缓冲区。
 *
 * ⚠ 线程安全：LVGL API 非线程安全，调用方必须持有 LVGL 锁
 *   （lvgl_port_lock / lvgl_port_unlock）；LVGL 任务上下文（事件回调、
 *   lv_timer 回调）内已持锁，可直接调用。
 */

/**
 * @brief 显示 Toast（替换当前内容并重新计时，固定显示 2 秒后渐隐）
 *
 * 首次调用时懒创建控件（挂 lv_layer_top）。正在显示或渐隐时再次调用，
 * 都会恢复完全不透明并重新计时。
 *
 * @param text 提示文本（UTF-8；内部复制，超长部分截断）
 */
void ui_toast_show(const char *text);

/**
 * @brief 兼容旧调用方的带时长版本
 *
 * 为保持既有调用点可编译而保留；按产品要求所有 Toast 都固定 2 秒渐隐，
 * 因此忽略 duration_ms，与 ui_toast_show 行为完全一致。
 *
 * @param text        提示文本（UTF-8；内部复制，超长部分截断）
 * @param duration_ms 已忽略的旧时长参数
 */
void ui_toast_show_ms(const char *text, uint32_t duration_ms);

#ifdef __cplusplus
}
#endif
