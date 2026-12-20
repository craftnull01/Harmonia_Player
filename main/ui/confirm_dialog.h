#pragma once

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file confirm_dialog.h
 * @brief 通用确认弹窗 + 全屏「请稍候」加载层（表世界 / 里世界共用）
 *
 * 两个用途：
 *   1. **确认弹窗**（`ui_confirm_show`）：半透明全屏遮罩 + 深灰圆角面板 +
 *      标题/正文/两个按钮。表世界「更多功能」入口（重启进另一个世界）和
 *      里世界「回到播放器」共用同一套样式与交互（2026-11 从
 *      ui/settings/settings_inner_confirm.c 里的一份私有实现抽出来）。
 *   2. **加载层**（`ui_busy_show`）：全屏不透明黑底 + 转圈 + 一行文字。
 *      用途是"重启前把最后一帧留在屏幕上"——AMOLED 在 ESP 复位期间不会被
 *      清屏，所以刷出这一帧后停几百毫秒再 `esp_restart()`，用户看到的是
 *      "点确认 → 出现提示 → 直接进另一个世界"，没有黑屏中间态。
 *
 * ⚠ 层级：两者都挂 `lv_layer_top()`。
 *   · 确认弹窗是**半透明遮罩**，按主界面的覆盖层规则只能挂顶层（放进屏幕树
 *     会被 LVGL 的覆盖判定优化吃掉，调暗丢失）；
 *   · 加载层虽然不透明，但只存在一帧 + 一小段延时后设备就重启，不需要参与
 *     "下层不重绘"的优化，挂顶层最省事（也保证压住一切）。
 *
 * ⚠ 全部接口须在 LVGL 任务/持锁上下文调用（与 ui/toast.h 相同约定）。
 */

/** 确认按钮回调（在 LVGL 事件回调里执行，已持锁） */
typedef void (*ui_confirm_ok_cb_t)(void *arg);

/** 确认弹窗参数 */
typedef struct {
    const char *title;        /**< 标题（必填） */
    const char *body;         /**< 正文，可含 "\n"（LVGL 只认 \n）；宽度固定 348 */
    const char *ok_text;      /**< 确认按钮文字（必填） */
    const char *cancel_text;  /**< 取消按钮文字；NULL 时用「取消」 */
    ui_confirm_ok_cb_t ok_cb; /**< 点确认后的动作（可为 NULL = 只关闭） */
    void *arg;                /**< 传给 ok_cb 的参数 */
} ui_confirm_cfg_t;

/**
 * @brief 弹出确认弹窗（已显示则忽略，不叠加第二个）
 *
 * 面板高度按正文行数自动计算：`78 + 行数×32 + 12 + 70`（标题区/正文/
 * 间隙/按钮区），与手写的 5 行面板 320px 完全一致。
 * 点遮罩空白处 = 取消。
 */
void ui_confirm_show(const ui_confirm_cfg_t *cfg);

/** @brief 关闭确认弹窗（没显示时为空操作） */
void ui_confirm_close(void);

/**
 * @brief 显示全屏加载层（不透明黑底 + 转圈 + 文字）
 *
 * 只创建一次，重复调用只更新文字。调用方负责之后自己 `lv_refr_now(NULL)`
 * 把这一帧真正刷进屏幕（本函数不刷屏：刷屏时机由调用方定，比如"先写 RTC
 * 再刷屏再重启"的顺序要求）。
 *
 * @param text 提示文字（如「正在前往更多功能」）；NULL 用默认「请稍候…」
 */
void ui_busy_show(const char *text);

/** @brief 隐藏/删除加载层（一般用不到：加载层之后就是重启；启动失败回退时用） */

/** @brief 加载层是否正在显示 */

#ifdef __cplusplus
}
#endif
