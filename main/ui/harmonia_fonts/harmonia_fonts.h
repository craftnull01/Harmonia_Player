#pragma once

#include "lvgl.h"

/*
 * Harmonia 中文界面字体。
 *
 * 四套小字号字体来自 LVGL 字体转换器，避免把完整中文字库塞进内部 RAM；
 * CJK 16 只覆盖常用字，因此运行期再挂接系统 NPF 全字库兜底，歌名、
 * 歌词和目录等动态内容遇到生僻字时也不会显示成方框。
 */
const lv_font_t *harmonia_font_cjk(void);
const lv_font_t *harmonia_font_num(void);

extern const lv_font_t font_grid_mono_14;
extern const lv_font_t font_grid_micro_10;
