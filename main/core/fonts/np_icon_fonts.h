/*******************************************************************************
 * np_icon_fonts.h
 * 播放页控制按钮图标字体（由 lv_font_conv 从 FontAwesome5 woff 生成，仅含符号）。
 *
 * np_icon_play_font：58px，U+F04B（播放）/ U+F04C（暂停）—— 原 montserrat_32 的 1.8 倍。
 * np_icon_skip_font：40px，U+F048（上一曲）/ U+F051（下一曲）—— 原 montserrat_28 的 1.4 倍。
 * 只包含这几个 LV_SYMBOL_* 符号；fallback 仍指向对应字号的内置 Montserrat。
 ******************************************************************************/
#ifndef NP_ICON_FONTS_H
#define NP_ICON_FONTS_H

#ifdef __cplusplus
extern "C" {
#endif

#include "lvgl.h"

extern const lv_font_t np_icon_play_font;
extern const lv_font_t np_icon_skip_font;

#ifdef __cplusplus
}
#endif

#endif /* NP_ICON_FONTS_H */
