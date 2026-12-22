#pragma once

#include "lvgl.h"

/*
 * Harmonia 中文界面字体。
 *
 * 四套小字号字体来自 LVGL 字体转换器，避免把完整中文字库塞进内部 RAM；
 * CJK 16 只覆盖常用字，固定 UI 文案遇到缺字时由系统 NPF 全字库兜底。
 * 歌名、目录名和歌词等动态正文必须整段使用同一套全字库（见
 * harmonia_font_content），不能让常用字与兜底字的 16/24px 字号混排。
 */
const lv_font_t *harmonia_font_cjk(void);
const lv_font_t *harmonia_font_num(void);
const lv_font_t *harmonia_font_content(void);

extern const lv_font_t font_grid_mono_14;
extern const lv_font_t font_grid_micro_10;
