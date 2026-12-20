#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file settings_page.h
 * @brief 播放设置页（四页滑动主界面的第 4 页）
 *
 * 九宫格布局（3×3，当前 5 格有内容 + 「更多功能」固定右下角），按钮默认无边框无背景、仅按下时黄色背景，
 * 图标与文字均随状态切换：
 *   - 播放模式（第 1 格）：图标随模式切换（LV_SYMBOL_LOOP 等 montserrat 符号），
 *     文字显示当前循环方式（全部/单曲/列表循环），点击轮换（NVS 持久化）
 *   - 顺序/随机播放（第 2 格）：顺序播 "AZ" 文字 / 随机播 LV_SYMBOL_SHUFFLE，
 *     文字（顺序/随机播放）随开关切换，点击切换并持久化
 *   - 睡眠定时（第 3 格）：**ICON_SLEEP_TIMER**（ic_sleep_timer.png，NPF 的 PUA
 *     字形，见 core/fonts/font_icons.h）；未定时显示 OFF，定时中每秒刷新剩余时间
 *     "分:秒"；点击在 15/30/45/60/90/120/180/240 分钟间轮换并保存为默认时长；
 *     长按 关闭/切到默认时长（初始默认 45 分钟）
 *   - 歌词开关（第 4 格，左中）：**ICON_LYRICS**（ic_lyrics.png，NPF 的 PUA 字形）
 *     + 歌词关闭 / 歌词开启 / 无歌词 / 无效歌词；点击切换总开关并重载当前歌词
 *   - 音效方案（第 5 格，中中，**QYOS fw 1.6.4 移植**）：喇叭符号 +
 *     原声直出 / 润泽人声 / 古典交响 / "未选"；点击弹出 3 个内置预设
 *     （参数见 core/hardware/audio/sound_preset.c，只改软件 EQ、不动硬件）
 *   - 「更多功能」（**第 9 格，固定右下角**，2026-12-13 用户要求固定）：
 *     **ICON_MORE** + 文字 "更多功能"；点击弹出说明弹窗：列出里世界提供的
 *     功能（WiFi对时 / USB传歌），并提供「重启」按钮（复用「前往里世界」
 *     确认弹窗与重启流程，见 ui/settings/settings_inner_confirm.c）。2026-11
 *     起它是这两个"需要切里世界"功能的唯一入口（设置菜单的 USB传歌行、
 *     时间与日期页的 WiFi对时行已删除）
 *   - 第 6~8 格留空（用来把「更多功能」顶到右下角）
 *   - ⚠ 音频输出相关的格子（原「输出设置」第 6 格、短暂存在的「耳机增益」第 7 格）
 *     2026-12-13 全部搬到 **设置菜单 →「音频输出」页**（输出模式 / 耳机增益 /
 *     DAC 滤波 / 解除音量限制），本页不再有这类入口。
 *
 * ⚠ 2026-12-13 按用户要求删除「EQ 选择」（原第 4 格）与「回放增益」
 *    （原第 5 格）：音频侧的 EQ / 回放增益实现与 NVS 配置保留（回放增益
 *    仍按配置生效），只是本页不再有这两个入口。同一天还删掉了「配置切换」
 *    （第 6 格）：`ui/config_slot_popup.c/.h`、`core/storage/config_slots.c`
 *    与 EQ 选择弹窗等无入口代码已删除（2026-12-20 完成剩余清理）。
 *
 * ⚠ 所有 ICON_* 都是烘进 `spiffs/system.npf` 的 PUA 字形（U+E000 起），只能用
 *    UI_SYSTEM_FONT（24px NPF）显示；换图标要重烘字体并同时刷字体分区。
 */

/**
 * @brief 创建播放设置页（tabview 的一个 tab）
 * @param tv lv_tabview 对象
 * @return tab 页对象
 */
lv_obj_t *settings_page_create(lv_obj_t *tv);

#ifdef __cplusplus
}
#endif
