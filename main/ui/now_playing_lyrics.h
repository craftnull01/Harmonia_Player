#pragma once

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file now_playing_lyrics.h
 * @brief 正在播放页的歌词层（半透明背景 + 三行歌词 + 渐变/滚动动画）
 *
 * 三行 = 上一行 / 当前行 / 下一行；当前行固定第二行、青色 #00FFFF，
 * 上下两行灰白 #F8F8FF（2026-12 用户要求）。当前行有翻译时多排一行。
 *
 * 由 ui/now_playing.c 在封面之后创建；只在「标题栏/控制栏隐藏 + 亮屏 +
 * 停在正在播放页 + 歌词开关打开 + 当前曲有有效歌词」时显示并更新。
 * 所有可见性/播放位置判断都在本模块的 30ms LVGL timer 里做，播放页只需：
 *   1. now_playing_lyrics_create(s_page)    创建（持 LVGL 锁）
 *   2. now_playing_lyrics_set_bars_visible()  控制栏显隐变化时同步
 *
 * 歌词数据通过 core/music/lyrics 的 lyrics_view_lock() 读取，锁内复制文本，
 * 不与切歌释放竞争。
 */
void now_playing_lyrics_create(lv_obj_t *parent);

/**
 * @brief 同步标题栏/控制栏是否可见（true = 控制器已显示，歌词层应隐藏）
 *
 * 由 now_playing.c 的 np_set_ui_visible()/now_playing_force_show_ui() 调用；
 * 只置状态，真正的淡出由 30ms timer 在下一拍执行（约 30ms 延迟）。
 */
void now_playing_lyrics_set_bars_visible(bool visible);

#ifdef __cplusplus
}
#endif
