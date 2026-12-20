/*******************************************************************************
 * font_icons.h —— 图标字体宏（**自动生成，不要手改**）
 *
 * 源文件：assets/icons 目录里的 PNG（白色 + alpha），由 tools/font/npf_build.py 烘进
 * `spiffs/system.npf` 的 PUA 段；码位记录在 assets/icons/icons.csv。
 *
 * 重新生成：python tools/font/npf_build.py         （图标尺寸跟随 PNG，2bpp，上限 32px）
 * 注意事项：
 *   · 图标只存在于 NPF 全字库，**必须用 UI_SYSTEM_FONT（24px）**的 label 才显示；
 *   · font 镜像和本头文件要一起更新，否则图标位置会错位（宏里是真实码位）；
 *   · 用法：lv_label_set_text(label, ICON_MORE " 设置");
 ******************************************************************************/
#ifndef FONT_ICONS_H
#define FONT_ICONS_H

/* U+E000  ic_more.png */
#define ICON_MORE "\xEE\x80\x80"

/* U+E001  ic_sleep_timer.png */
#define ICON_SLEEP_TIMER "\xEE\x80\x81"

/* U+E002  ic_brightness.png */
#define ICON_BRIGHTNESS "\xEE\x80\x82"

/* U+E004  ic_bluetooth.png */
#define ICON_BLUETOOTH "\xEE\x80\x84"

/* U+E005  ic_calendar.png */
#define ICON_CALENDAR "\xEE\x80\x85"

/* U+E006  ic_clickwheel.png */
#define ICON_CLICKWHEEL "\xEE\x80\x86"

/* U+E008  ic_about.png */
#define ICON_ABOUT "\xEE\x80\x88"

/* U+E009  ic_clickwheel_fill.png */
#define ICON_CLICKWHEEL_FILL "\xEE\x80\x89"

/* U+E00A  ic_headphones.png */
#define ICON_HEADPHONES "\xEE\x80\x8A"

/* U+E00B  ic_playback_setting.png */
#define ICON_PLAYBACK_SETTING "\xEE\x80\x8B"

/* U+E00C  ic_sleeptimer_setting.png */
#define ICON_SLEEPTIMER_SETTING "\xEE\x80\x8C"

/* U+E00F  ic_lyrics.png */
#define ICON_LYRICS "\xEE\x80\x8F"

#endif /* FONT_ICONS_H */
