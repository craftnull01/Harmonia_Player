#pragma once

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Harmonia 统一开关：轨道 35×17，滑块 10×10。
 * 开 = 信号橙实心轨道 + 白色滑块（靠右）；关 = 空心墨色描边 + 墨色滑块（靠左）。
 * 控件本身不接收点击，放在整行点击热区内，由热区切换状态后调用 set_state。 */
#define HARMONIA_TOGGLE_WIDTH   35
#define HARMONIA_TOGGLE_HEIGHT  17

/* 必须在 LVGL 任务内创建与更新。 */
lv_obj_t *harmonia_toggle_create(lv_obj_t *parent, int x, int y, bool on);
void harmonia_toggle_set_state(lv_obj_t *toggle, bool on);

#ifdef __cplusplus
}
#endif
