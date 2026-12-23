// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

/*******************************************************************************
 * watchface.c
 * EVA 风格时钟表盘（兼锁屏，2026-12-20 第三版：整张 EVA 底图 + 数据叠层）。
 *
 * 视觉按用户提供的 `G:\block.txt` 与三张 460×460 底图重做：
 *   - 三张底图（标准作战 / 紧急事态 / 初号机觉醒）以 JPEG 常量嵌入固件，
 *     后台任务用 cover_jpeg 解码为 RGB565 放 PSRAM，切换主题只换图片源；
 *   - 底图本身已含 NERV//MAGI-01、活動限界/緊急事態/覚醒状態、シンクロ率等
 *     装饰文字，本模块只叠动态数据：顶部电量电压、主时钟、秒框、同步率、
 *     波形区内播放时的状态微标 + 滚动歌名（最上层，沿用正在播放页标题栏的
 *     系统字体与显示名规则）与双通道示波器；
 *   - 底图上的幽灵 88:88 是暗色轮廓；用黑色小矩形盖掉后按实际标签几何重画
 *     暗色 "88:88" + 亮色时间，避免旧底图数字与新字体错位；
 *   - 黑胶唱机是独立固定表盘，不参与点击轮换；其余两套 EVA 表盘在点击时
 *     互相切换；低电量（<20%）且未插电/未充电时自动切到紧急事态，电量恢复后
 *     回到用户选中的样式；
 *   - 时间/电量来自 PCF85063A RTC 与 AXP2101，歌名来自 player_controller，
 *     波形来自 QMI8658 合加速度；IMU 不存在时降级为静止正弦波。
 *
 * 挂载方式：不改 LVGL 活动屏幕，挂在 lv_scr_act() 的最上层覆盖层，进入时
 * 移到最前；主界面、各页状态与后台数据都保留。
 *
 * 锁屏状态机：
 *   power_service 无操作超时 → 调 watchface_request_lock()（仅置标志）
 *   50ms timer → wf_do_lock()：显示覆盖层、通知 power_service 已锁屏、
 *               打开 IMU、初始化数据、重置显示计时；
 *   显示满 15 分钟（暂停播放时为 10 分钟）→ power_service_request_screen_off()，
 *               关闭 IMU，屏幕熄灭但覆盖层/锁屏状态保留；任何按键都会重置
 *               显示计时并撤销尚未执行的熄屏请求（单击屏幕只切换主题，不重置）；
 *   双键（无论锁屏亮屏还是黑屏）→ 回到正常亮屏界面并解锁；
 *   正常亮屏界面双键 → 息屏（黑屏），不进入表盘锁屏。
 ******************************************************************************/

#include "ui/watchface.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "core/fonts/system_font.h"
#include "core/hardware/audio/audio.h"
#include "core/hardware/audio/mp3_player.h"
#include "core/hardware/battery.h"
#include "core/hardware/imu.h"
#include "core/hardware/rtc.h"
#include "core/image/cover_jpeg.h"
#include "core/player/player_controller.h"
#include "core/storage/playlist.h"
#include "core/storage/config_store.h"
#include "core/ui/lvgl_port.h"
#include "core/utils/power_service.h"
#include "core/utils/task_psram.h"
#include "ui/watchface_bg.h"
#include "ui/watchface_standby_bg.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "lvgl.h"

/* 时钟专用字体（main/core/fonts/ 下独立生成，不影响 UI 其他位置字号）
 * DSEG7 数字字体按三种主题各自的幽灵数字轮廓做了不同的横向压缩/加宽；
 * Oswald 用于电量与同步率/状态微标；歌名直接复用正在播放页标题栏的
 * 系统字库（UI_SYSTEM_FONT 24px，按与标题栏相同的 140% 比例缩放）。 */
LV_FONT_DECLARE(font_dseg7_bold_104);
LV_FONT_DECLARE(font_dseg7_bold_100);
LV_FONT_DECLARE(font_dseg7_bold_92);
LV_FONT_DECLARE(font_dseg7_bold_44);
LV_FONT_DECLARE(font_oswald_bold_18);
LV_FONT_DECLARE(font_oswald_bold_13);
LV_FONT_DECLARE(font_standby_time);
LV_FONT_DECLARE(font_standby_small);

#define WF_TICK_MS             50u      /* 表盘刷新周期（波形推送节奏） */
#define WF_LOCK_SCREEN_OFF_US  (15LL * 60 * 1000000LL)  /* 非暂停：显示 15 分钟后熄屏 */
#define WF_PAUSED_SCREEN_OFF_US (10LL * 60 * 1000000LL) /* 暂停：显示 10 分钟后熄屏 */
#define WF_TIME_REFRESH_TICKS  20u      /* 1s 读一次 RTC */
#define WF_MUSIC_REFRESH_TICKS 4u       /* 200ms 刷新一次歌曲信息 */
#define WF_BATT_REFRESH_TICKS  20u      /* 1s 刷新一次电量 */

#define WF_BG_W 460
#define WF_BG_H 460
#define WF_WAVE_POINTS 60
/* 黑胶唱机表盘：纸张底、墨盘、暖白大时间与橙/黑仪表指示，来自用户参考图。 */
#define WF_STB_PAPER       0xE8E6E2u
#define WF_STB_TIME_COLOR  0xE9E7E3u
#define WF_STB_ORANGE_COLOR 0xEB4C1Eu
#define WF_STB_HOUR_COLOR   0x171614u
/* 与 tools/make_standby_watchface_bg.py 的同心圆几何保持一致。黑盘半径放大
   到旧版第一圈的 124px 后，外露的两圈分别承载秒点和分点，最外为小时刻度。 */
#define WF_STB_CENTER_X 230
#define WF_STB_CENTER_Y 230
#define WF_STB_SECOND_R 151.0f
#define WF_STB_MINUTE_R 177.0f
#define WF_STB_HOUR_INNER_R 190.0f
#define WF_STB_HOUR_OUTER_R 214.0f
#define WF_STB_HOUR_TICK_WIDTH 4
#define WF_STB_SECOND_DOT_D 8
#define WF_STB_MINUTE_DOT_D 11
#define WF_STB_HOUR_COUNT 12
#define WF_STB_PI 3.14159265f
/* 与 now_playing.c 的 NP_TITLE_SCALE 保持一致：系统 24px 字体放大 140% */
#define WF_SONG_TITLE_SCALE 358u

typedef enum {
    WF_MODE_NORMAL = 0,     /* 标准作战态（橙/黄） */
    WF_MODE_EMERGENCY,      /* 低电量警报态（红黑警戒 <20%） */
    WF_MODE_AWAKENING,      /* 初号机觉醒态（紫 + 荧光绿） */
    WF_MODE_STANDBY,        /* 用户参考图：黑胶唱机 / 黑盘暖纸风 */
    WF_MODE_COUNT
} wf_mode_t;

/* 每个主题的配色、底图与全部控件几何（坐标按三张底图实测调过） */
typedef struct {
    const watchface_bg_asset_t *asset;

    uint32_t ghost_color;       /* 暗色 "88:88" 轮廓颜色（取底图幽灵数字色） */
    uint32_t time_color;
    uint32_t sec_color;
    uint32_t sync_color;
    uint32_t song_color;        /* 歌曲名颜色（波形图上层，中暗色） */
    uint32_t song_tag_color;    /* 播放状态微标颜色（仅播放时的 NOW PLAYING） */
    uint32_t wave_a;
    uint32_t wave_b;
    uint32_t batt_color;

    const lv_font_t *time_font;
    int16_t time_x;
    int16_t time_y;
    int16_t sec_x;
    int16_t sec_y;

    /* 盖掉底图幽灵数字与右上角旧状态文字的黑块 */
    int16_t mask_digits_x;
    int16_t mask_digits_y;
    int16_t mask_digits_w;
    int16_t mask_digits_h;
    int16_t mask_batt_x;
    int16_t mask_batt_y;
    int16_t mask_batt_w;
    int16_t mask_batt_h;

    /* 觉醒态的顶部绿色状态条（盖掉底图旧 SYNC 条后自绘） */
    bool batt_pill;
    int16_t pill_x;
    int16_t pill_y;
    int16_t pill_w;
    int16_t pill_h;

    /* 电量文字（固定宽度、居中排版） */
    int16_t batt_x;
    int16_t batt_y;
    int16_t batt_w;

    /* 同步率文字右对齐框（固定宽度 + 右对齐，宽度变化不会跑位） */
    int16_t sync_x;
    int16_t sync_y;
    int16_t sync_w;

    int16_t chart_x;
    int16_t chart_y;
    int16_t chart_w;
    int16_t chart_h;
} wf_theme_t;

static const wf_theme_t s_themes[WF_MODE_COUNT] = {
    /* 标准作战态：底图幽灵数字 x39..343 y164..269；秒框 x357..423 y162..214；
       右上状态框内文字区域约 x303..440 y25..70（含黄色箭头左缘 x285 起）。 */
    [WF_MODE_NORMAL] = {
        .asset = &watchface_bg_normal,
        .ghost_color = 0x261101, .time_color = 0xFF6200, .sec_color = 0xFF6200,
        .sync_color = 0x39FF14, .song_color = 0x994400, .song_tag_color = 0x552200,
        .wave_a = 0xFF6200, .wave_b = 0x39FF14, .batt_color = 0xFFCC00,
        .time_font = &font_dseg7_bold_104, .time_x = 32, .time_y = 164,
        .sec_x = 359, .sec_y = 166,
        .mask_digits_x = 30, .mask_digits_y = 160,
        .mask_digits_w = 320, .mask_digits_h = 113,
        .mask_batt_x = 285, .mask_batt_y = 25,
        .mask_batt_w = 155, .mask_batt_h = 45,
        .batt_pill = false,
        .batt_x = 303, .batt_y = 40, .batt_w = 136,
        .sync_x = 368, .sync_y = 310, .sync_w = 70,
        .chart_x = 55, .chart_y = 340, .chart_w = 380, .chart_h = 63,
    },
    /* 紧急事态：底图幽灵数字 x41..337 y181..281；秒框 x353..419 y180..228；
       右上状态框 x304..437 y37..75（保留底部 AKPVIRT 装饰条）。 */
    [WF_MODE_EMERGENCY] = {
        .asset = &watchface_bg_emergency,
        .ghost_color = 0x3A0A0B, .time_color = 0xE60012, .sec_color = 0xE60012,
        .sync_color = 0xE60012, .song_color = 0x8C000B, .song_tag_color = 0x4D0006,
        .wave_a = 0xE60012, .wave_b = 0x80000A, .batt_color = 0xFFCC00,
        .time_font = &font_dseg7_bold_100, .time_x = 34, .time_y = 181,
        .sec_x = 355, .sec_y = 182,
        .mask_digits_x = 31, .mask_digits_y = 178,
        .mask_digits_w = 318, .mask_digits_h = 107,
        .mask_batt_x = 304, .mask_batt_y = 37,
        .mask_batt_w = 134, .mask_batt_h = 39,
        .batt_pill = false,
        .batt_x = 303, .batt_y = 48, .batt_w = 136,
        .sync_x = 362, .sync_y = 334, .sync_w = 70,
        .chart_x = 57, .chart_y = 365, .chart_w = 366, .chart_h = 55,
    },
    /* 初号机觉醒：底图幽灵数字 x41..338 y160..250（宽扁）；秒框 x349..419
       y155..203；右上绿色条 x285..438 y26..50。遮罩 y 不超过 252，避免盖到
       底图 y253 的分隔线和 y260 的页脚小字。 */
    [WF_MODE_AWAKENING] = {
        .asset = &watchface_bg_awakening,
        .ghost_color = 0x190F27, .time_color = 0x39FF14, .sec_color = 0x39FF14,
        .sync_color = 0x39FF14, .song_color = 0x6935C2, .song_tag_color = 0x3B1D6E,
        .wave_a = 0x39FF14, .wave_b = 0x8A2BE2, .batt_color = 0x000000,
        .time_font = &font_dseg7_bold_92, .time_x = 33, .time_y = 159,
        .sec_x = 353, .sec_y = 157,
        .mask_digits_x = 31, .mask_digits_y = 156,
        .mask_digits_w = 317, .mask_digits_h = 96,
        .batt_pill = true,
        .pill_x = 285, .pill_y = 26, .pill_w = 154, .pill_h = 25,
        .batt_x = 295, .batt_y = 31, .batt_w = 136,
        .sync_x = 355, .sync_y = 293, .sync_w = 70,
        .chart_x = 46, .chart_y = 322, .chart_w = 383, .chart_h = 70,
    },
};

static const char *TAG = "watchface";

/* UI 对象句柄（仅 LVGL 任务访问） */
static lv_obj_t *s_root;
static lv_obj_t *s_img_bg;
static lv_obj_t *s_mask_digits;
static lv_obj_t *s_mask_batt;
static lv_obj_t *s_batt_pill;
static lv_obj_t *s_lbl_time_bg;       /* 暗色 "88:88" 底衬 */
static lv_obj_t *s_lbl_time_hm;
static lv_obj_t *s_lbl_time_sec;
static lv_obj_t *s_lbl_batt;
static lv_obj_t *s_lbl_sync_val;
static lv_obj_t *s_lbl_song_tag;
static lv_obj_t *s_lbl_song_title;
static lv_obj_t *s_chart_sync;
static lv_chart_series_t *s_ser_wave_a;
static lv_chart_series_t *s_ser_wave_b;

/* 新增的黑胶唱机表盘独立覆盖层（仅用纯色 + 字体 + 一张背景，不改旧三套布局）。 */
static lv_obj_t *s_stb_root;
static lv_obj_t *s_stb_img_bg;
static lv_obj_t *s_stb_lbl_time;
static lv_obj_t *s_stb_lbl_date;
static lv_obj_t *s_stb_hour_ticks[WF_STB_HOUR_COUNT];
static lv_point_precise_t s_stb_hour_points[WF_STB_HOUR_COUNT][2];
static lv_obj_t *s_stb_second_dot;
static lv_obj_t *s_stb_minute_dot;
static int8_t s_stb_active_hour_tick = -1;

/* 四张底图解码结果（静态描述符，像素缓冲在 PSRAM） */
static lv_image_dsc_t s_bg_dsc[WF_MODE_COUNT];
static bool s_bg_ready[WF_MODE_COUNT];

/* 跨任务请求标志（对外接口只写这些） */
static volatile bool s_request_lock;
static volatile bool s_request_unlock;
static volatile bool s_request_activity;
static volatile bool s_locked;

/* 表盘运行状态（LVGL 任务单线程访问） */
static bool s_created;
static wf_mode_t s_mode = WF_MODE_NORMAL;
static uint8_t s_hour;
static uint8_t s_min;
static uint8_t s_sec;
static uint16_t s_year;
static uint8_t s_month;
static uint8_t s_day;
static bool s_rtc_ok;
static bool s_batt_ok;
static uint8_t s_batt_percent;
static bool s_batt_external;        /* 插着 USB 或正在充电（显示 EXTERNAL，且不触发低电警报） */
static uint8_t s_clock_style;       /* 用户选择的表盘：0=黑胶唱机，1=标准作战，2=初号机觉醒 */
static uint32_t s_tick_count;
static int64_t s_lock_show_us;
static bool s_screen_off_requested;

/* IMU 波形状态 */
static float s_imu_env;             /* 晃动强度包络 */
static float s_imu_pct;             /* 平滑后的同步率百分比 */

static float s_wave_phase;          /* 波形相位，每 50ms +0.25 */

/* ------------------------------------------------------------------ */
/* 小工具                                                              */
/* ------------------------------------------------------------------ */

/* 覆盖层里的装饰控件不允许拦截点击（点击用于切换主题，由 s_root 接收） */
static void wf_make_passive(lv_obj_t *obj)
{
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(obj, LV_SCROLLBAR_MODE_OFF);
}

static void wf_set_label_text_if_changed(lv_obj_t *lbl, const char *text)
{
    if (lbl == NULL || text == NULL) {
        return;
    }
    const char *old = lv_label_get_text(lbl);
    if (old == NULL || strcmp(old, text) != 0) {
        lv_label_set_text(lbl, text);
    }
}

/* 黑块盖住底图上会被动态文字替换的区域 */
static void wf_create_mask(lv_obj_t *parent, lv_obj_t **out)
{
    lv_obj_t *m = lv_obj_create(parent);
    lv_obj_set_pos(m, 0, 0);
    lv_obj_set_size(m, 0, 0);
    lv_obj_set_style_bg_color(m, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(m, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(m, 0, 0);
    lv_obj_set_style_radius(m, 0, 0);
    lv_obj_set_style_pad_all(m, 0, 0);
    lv_obj_set_style_outline_width(m, 0, 0);
    lv_obj_set_style_shadow_width(m, 0, 0);
    wf_make_passive(m);
    *out = m;
}

/* 黑胶唱机表盘文字。时间使用 Montserrat Bold 60px，日期使用 Medium 12px；
   全部挂在独立覆盖层上，避免影响旧三套 EVA 表盘的字体和坐标。 */
static lv_obj_t *wf_stb_label(lv_obj_t *parent, const lv_font_t *font,
                              uint32_t color, int x, int y, int w,
                              lv_text_align_t align, const char *text,
                              int letter_space)
{
    lv_obj_t *lbl = lv_label_create(parent);
    lv_obj_set_style_text_font(lbl, font, 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(color), 0);
    lv_obj_set_style_text_align(lbl, align, 0);
    lv_obj_set_style_text_letter_space(lbl, letter_space, 0);
    lv_obj_set_pos(lbl, x, y);
    lv_obj_set_width(lbl, w);
    lv_label_set_text(lbl, text);
    wf_make_passive(lbl);
    return lbl;
}

static lv_obj_t *wf_stb_create_dot(lv_obj_t *parent, int diameter)
{
    lv_obj_t *dot = lv_obj_create(parent);
    lv_obj_set_size(dot, diameter, diameter);
    lv_obj_set_style_bg_color(dot, lv_color_hex(WF_STB_ORANGE_COLOR), 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(dot, 0, 0);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_all(dot, 0, 0);
    lv_obj_set_style_outline_width(dot, 0, 0);
    lv_obj_set_style_shadow_width(dot, 0, 0);
    lv_obj_add_flag(dot, LV_OBJ_FLAG_HIDDEN); /* RTC 尚未读到时先不显示假位置 */
    wf_make_passive(dot);
    return dot;
}

/* 零度在 12 点方向，顺时针；先算圆心再扣半边长，保证点中心落在细圆环上。 */
static void wf_stb_place_dot(lv_obj_t *dot, float angle_deg, float radius,
                             int diameter)
{
    const float rad = angle_deg * WF_STB_PI / 180.0f;
    const int32_t cx = (int32_t)lroundf((float)WF_STB_CENTER_X
                                        + sinf(rad) * radius);
    const int32_t cy = (int32_t)lroundf((float)WF_STB_CENTER_Y
                                        - cosf(rad) * radius);
    lv_obj_set_pos(dot, cx - diameter / 2, cy - diameter / 2);
}

/* 黑胶唱机动态指针：内细环=秒，外细环=分，最外 12 枚大刻度=时。
   分针按“分+秒/60”连续前进；秒点每秒走 6°；只有当前小时的大刻度为橙。 */
static void wf_stb_refresh_dial(void)
{
    if (s_stb_second_dot == NULL || s_stb_minute_dot == NULL) {
        return;
    }
    if (!s_rtc_ok) {
        lv_obj_add_flag(s_stb_second_dot, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_stb_minute_dot, LV_OBJ_FLAG_HIDDEN);
        if (s_stb_active_hour_tick != -1) {
            for (int i = 0; i < WF_STB_HOUR_COUNT; ++i) {
                lv_obj_set_style_line_color(s_stb_hour_ticks[i],
                                            lv_color_hex(WF_STB_HOUR_COLOR), 0);
            }
            s_stb_active_hour_tick = -1;
        }
        return;
    }

    lv_obj_remove_flag(s_stb_second_dot, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_stb_minute_dot, LV_OBJ_FLAG_HIDDEN);
    wf_stb_place_dot(s_stb_second_dot, (float)(s_sec % 60u) * 6.0f,
                     WF_STB_SECOND_R, WF_STB_SECOND_DOT_D);
    const float minute_pos = (float)(s_min % 60u) + (float)(s_sec % 60u) / 60.0f;
    wf_stb_place_dot(s_stb_minute_dot, minute_pos * 6.0f,
                     WF_STB_MINUTE_R, WF_STB_MINUTE_DOT_D);

    const int8_t active = (int8_t)(s_hour % 12u);
    if (active != s_stb_active_hour_tick) {
        for (int i = 0; i < WF_STB_HOUR_COUNT; ++i) {
            lv_obj_set_style_line_color(s_stb_hour_ticks[i],
                                        lv_color_hex(i == active
                                                     ? WF_STB_ORANGE_COLOR
                                                     : WF_STB_HOUR_COLOR), 0);
        }
        s_stb_active_hour_tick = active;
    }
}

/* 参考图「黑胶唱机」表盘：不重新布局旧三套 EVA 界面，单独建一层不透明
   纸面覆盖层盖在上面；旧对象仍在下面按原逻辑刷新，但只有本层可见。 */
static void wf_create_standby_ui(void)
{
    s_stb_root = lv_obj_create(s_root);
    lv_obj_set_pos(s_stb_root, 0, 0);
    lv_obj_set_size(s_stb_root, WF_BG_W, WF_BG_H);
    lv_obj_set_style_bg_color(s_stb_root, lv_color_hex(WF_STB_PAPER), 0);
    lv_obj_set_style_bg_opa(s_stb_root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_stb_root, 0, 0);
    lv_obj_set_style_radius(s_stb_root, 0, 0);
    lv_obj_set_style_pad_all(s_stb_root, 0, 0);
    lv_obj_set_style_outline_width(s_stb_root, 0, 0);
    lv_obj_set_style_shadow_width(s_stb_root, 0, 0);
    wf_make_passive(s_stb_root);

    s_stb_img_bg = lv_image_create(s_stb_root);
    lv_obj_set_pos(s_stb_img_bg, 0, 0);
    lv_obj_set_size(s_stb_img_bg, WF_BG_W, WF_BG_H);
    lv_obj_set_style_bg_opa(s_stb_img_bg, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_stb_img_bg, 0, 0);
    lv_obj_set_style_pad_all(s_stb_img_bg, 0, 0);
    lv_obj_add_flag(s_stb_img_bg, LV_OBJ_FLAG_HIDDEN);
    wf_make_passive(s_stb_img_bg);

    /* 小时主刻度由 RTC 着色：非当前小时为墨色，当前小时为橙色。
       它们位于烘焙底图之上，与底图里 48 枚浅灰分钟细纹共同构成时标圈。 */
    for (int i = 0; i < WF_STB_HOUR_COUNT; ++i) {
        const float rad = (float)i * 2.0f * WF_STB_PI / (float)WF_STB_HOUR_COUNT;
        const float s = sinf(rad);
        const float c = cosf(rad);
        s_stb_hour_points[i][0].x = (lv_value_precise_t)lroundf(
            (float)WF_STB_CENTER_X + s * WF_STB_HOUR_INNER_R);
        s_stb_hour_points[i][0].y = (lv_value_precise_t)lroundf(
            (float)WF_STB_CENTER_Y - c * WF_STB_HOUR_INNER_R);
        s_stb_hour_points[i][1].x = (lv_value_precise_t)lroundf(
            (float)WF_STB_CENTER_X + s * WF_STB_HOUR_OUTER_R);
        s_stb_hour_points[i][1].y = (lv_value_precise_t)lroundf(
            (float)WF_STB_CENTER_Y - c * WF_STB_HOUR_OUTER_R);

        lv_obj_t *tick = lv_line_create(s_stb_root);
        lv_obj_set_pos(tick, 0, 0);
        lv_obj_set_size(tick, WF_BG_W, WF_BG_H);
        lv_line_set_points(tick, s_stb_hour_points[i], 2);
        lv_obj_set_style_line_width(tick, WF_STB_HOUR_TICK_WIDTH, 0);
        lv_obj_set_style_line_rounded(tick, true, 0);
        lv_obj_set_style_line_color(tick, lv_color_hex(WF_STB_HOUR_COLOR), 0);
        wf_make_passive(tick);
        s_stb_hour_ticks[i] = tick;
    }

    /* 第一圈细环走秒点，第二圈细环走略大的分点。 */
    s_stb_second_dot = wf_stb_create_dot(s_stb_root, WF_STB_SECOND_DOT_D);
    s_stb_minute_dot = wf_stb_create_dot(s_stb_root, WF_STB_MINUTE_DOT_D);

    /* 黑盘内仅保留时间与日期两行，去掉旧顶部小字和底角四组状态文字。 */
    s_stb_lbl_time = wf_stb_label(s_stb_root, &font_standby_time,
                                  WF_STB_TIME_COLOR, 0, 195, WF_BG_W,
                                  LV_TEXT_ALIGN_CENTER, "--:--", 0);
    s_stb_lbl_date = wf_stb_label(s_stb_root, &font_standby_small,
                                  0x8A8680u, 0, 248, WF_BG_W,
                                  LV_TEXT_ALIGN_CENTER, "---- - -- - --", 0);

    lv_obj_add_flag(s_stb_root, LV_OBJ_FLAG_HIDDEN);
}

/* ------------------------------------------------------------------ */
/* 主题应用                                                            */
/* ------------------------------------------------------------------ */

/* 切换主题时更新底图、配色、遮罩、字体与各标签几何 */
static void wf_apply_mode(void)
{
    /* 黑胶唱机是独立的整屏覆盖层：不套用旧 EVA 主题的遮罩/坐标表。 */
    if (s_mode == WF_MODE_STANDBY) {
        if (s_bg_ready[WF_MODE_STANDBY]) {
            lv_image_set_src(s_stb_img_bg, &s_bg_dsc[WF_MODE_STANDBY]);
            lv_obj_remove_flag(s_stb_img_bg, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_stb_img_bg, LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_remove_flag(s_stb_root, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_stb_root);
        lv_obj_invalidate(s_root);
        return;
    }

    lv_obj_add_flag(s_stb_root, LV_OBJ_FLAG_HIDDEN);
    const wf_theme_t *t = &s_themes[s_mode];

    /* 底图：未解码完成时先隐藏，解码任务完成后会按当前模式补上 */
    if (s_bg_ready[s_mode]) {
        lv_image_set_src(s_img_bg, &s_bg_dsc[s_mode]);
        lv_obj_remove_flag(s_img_bg, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_img_bg, LV_OBJ_FLAG_HIDDEN);
    }

    /* 幽灵数字区与右上状态框的遮罩 */
    lv_obj_set_pos(s_mask_digits, t->mask_digits_x, t->mask_digits_y);
    lv_obj_set_size(s_mask_digits, t->mask_digits_w, t->mask_digits_h);

    if (t->batt_pill) {
        lv_obj_add_flag(s_mask_batt, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_batt_pill, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(s_batt_pill, t->pill_x, t->pill_y);
        lv_obj_set_size(s_batt_pill, t->pill_w, t->pill_h);
    } else {
        lv_obj_remove_flag(s_mask_batt, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_batt_pill, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(s_mask_batt, t->mask_batt_x, t->mask_batt_y);
        lv_obj_set_size(s_mask_batt, t->mask_batt_w, t->mask_batt_h);
    }

    /* 主时钟：底衬 "88:88" 与活动时间用同一字体、同一坐标，保证完全重合 */
    lv_obj_set_style_text_font(s_lbl_time_bg, t->time_font, 0);
    lv_obj_set_style_text_font(s_lbl_time_hm, t->time_font, 0);
    lv_obj_set_style_text_color(s_lbl_time_bg, lv_color_hex(t->ghost_color), 0);
    lv_obj_set_style_text_color(s_lbl_time_hm, lv_color_hex(t->time_color), 0);
    lv_obj_set_pos(s_lbl_time_bg, t->time_x, t->time_y);
    lv_obj_set_pos(s_lbl_time_hm, t->time_x, t->time_y);

    lv_obj_set_style_text_color(s_lbl_time_sec, lv_color_hex(t->sec_color), 0);
    lv_obj_set_pos(s_lbl_time_sec, t->sec_x, t->sec_y);

    lv_obj_set_style_text_color(s_lbl_batt, lv_color_hex(t->batt_color), 0);
    lv_obj_set_pos(s_lbl_batt, t->batt_x, t->batt_y);
    lv_obj_set_width(s_lbl_batt, t->batt_w);

    lv_obj_set_style_text_color(s_lbl_sync_val, lv_color_hex(t->sync_color), 0);
    lv_obj_set_pos(s_lbl_sync_val, t->sync_x, t->sync_y);
    lv_obj_set_width(s_lbl_sync_val, t->sync_w);

    /* 歌曲信息（状态微标 + 歌名）在波形框内纵向居中后整体下移 17%
       （相对波形框高度，三态分别约 10/9/12px）；创建后再 move_foreground
       提到最上层，所以波形线条不会压住文字。 */
    lv_obj_set_style_text_color(s_lbl_song_tag, lv_color_hex(t->song_tag_color), 0);
    lv_obj_set_style_text_color(s_lbl_song_title, lv_color_hex(t->song_color), 0);
    const int16_t chart_cy = t->chart_y + t->chart_h / 2;
    /* transform_scale 不改变布局高度，居中要用缩放后的视觉高度计算 */
    const int16_t title_h =
        (lv_font_get_line_height(UI_SYSTEM_FONT) * (int32_t)WF_SONG_TITLE_SCALE
         + 128) / 256;
    const int16_t tag_h = lv_font_get_line_height(&font_oswald_bold_13);
    const int16_t song_dy = (int16_t)((t->chart_h * 17 + 50) / 100);
    const int16_t song_y = chart_cy - title_h / 2 + song_dy;
    /* 逻辑宽度除以缩放比例，视觉宽度仍等于波形框宽度 */
    const int16_t song_title_w =
        (int16_t)((t->chart_w * 256 + (int16_t)WF_SONG_TITLE_SCALE / 2)
                  / (int16_t)WF_SONG_TITLE_SCALE);
    lv_obj_set_width(s_lbl_song_tag, t->chart_w);
    lv_obj_set_width(s_lbl_song_title, song_title_w);
    lv_obj_set_pos(s_lbl_song_title, t->chart_x, song_y);
    lv_obj_set_pos(s_lbl_song_tag, t->chart_x, song_y - tag_h);

    lv_obj_set_pos(s_chart_sync, t->chart_x, t->chart_y);
    lv_obj_set_size(s_chart_sync, t->chart_w, t->chart_h);
    if (s_ser_wave_a != NULL && s_ser_wave_b != NULL) {
        lv_chart_set_series_color(s_chart_sync, s_ser_wave_a,
                                  lv_color_hex(t->wave_a));
        lv_chart_set_series_color(s_chart_sync, s_ser_wave_b,
                                  lv_color_hex(t->wave_b));
    }

    lv_obj_invalidate(s_root);
}

/* 按电量与用户选择计算当前应显示的主题（低电量且未充电时强制紧急事态） */
static void wf_update_mode(void)
{
    wf_mode_t want;
    if (s_batt_ok && s_batt_percent < 20 && !s_batt_external) {
        want = WF_MODE_EMERGENCY;
    } else if (s_clock_style == WATCHFACE_STYLE_STANDBY) {
        want = WF_MODE_STANDBY;
    } else if (s_clock_style == WATCHFACE_STYLE_AWAKENING) {
        want = WF_MODE_AWAKENING;
    } else {
        want = WF_MODE_NORMAL;
    }
    if (want != s_mode) {
        s_mode = want;
        wf_apply_mode();
    }
}

/* 点击表盘只在两套 EVA 表盘之间切换（标准作战↔初号机觉醒）。黑胶唱机是
   独立固定风格，不参与轮换；设置页仍可显式选择任意一种。低电量警报态
   由电量决定，不参与手动切换。 */
static void wf_screen_click_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) {
        return;
    }
    if (s_batt_ok && s_batt_percent < 20 && !s_batt_external) {
        return;
    }
    if (s_clock_style == WATCHFACE_STYLE_STANDBY) {
        return;
    }
    s_clock_style = (s_clock_style == WATCHFACE_STYLE_AWAKENING)
                        ? WATCHFACE_STYLE_NORMAL
                        : WATCHFACE_STYLE_AWAKENING;
    config_store_set_clock_style_v2(s_clock_style);
    wf_update_mode();
    if (s_mode != WF_MODE_EMERGENCY) {
        ESP_LOGI(TAG, "style -> %u (mode %d)", (unsigned)s_clock_style,
                 (int)s_mode);
    }
}

/* 重置锁屏显示倒计时：按键活动/从熄屏唤醒共用。
   如果已有尚未执行的停屏请求则撤销；若此前已因超时停用了 IMU，重新打开。 */
static void wf_reset_display_timer(void)
{
    s_lock_show_us = esp_timer_get_time();
    if (s_screen_off_requested) {
        s_screen_off_requested = false;
        power_service_cancel_screen_off_request();
        if (!power_service_is_screen_off()) {
            (void)imu_set_active(true);
        }
    }
}

/* ------------------------------------------------------------------ */
/* 背景 JPEG 后台解码                                                  */
/* ------------------------------------------------------------------ */

/* 解码任务：Core1 低优先级、PSRAM 栈；逐张解码后用 LVGL 锁设置描述符。
   ⚠ cover_jpeg 的约定：解码（尤其软解 100~300ms）不能放在 LVGL 任务里。 */
static void wf_bg_decode_task(void *arg)
{
    (void)arg;
    static const watchface_bg_asset_t *const assets[WF_MODE_COUNT] = {
        [WF_MODE_NORMAL] = &watchface_bg_normal,
        [WF_MODE_EMERGENCY] = &watchface_bg_emergency,
        [WF_MODE_AWAKENING] = &watchface_bg_awakening,
        [WF_MODE_STANDBY] = &watchface_bg_standby,
    };

    for (int i = 0; i < WF_MODE_COUNT; i++) {
        lv_image_dsc_t dsc;
        memset(&dsc, 0, sizeof(dsc));
        esp_err_t err = cover_jpeg_decode(assets[i]->data, assets[i]->size, &dsc);
        if (err == ESP_OK) {
            lvgl_port_lock(-1);
            s_bg_dsc[i] = dsc;
            s_bg_ready[i] = true;
            if ((int)s_mode == i) {
                if (i == WF_MODE_STANDBY) {
                    if (s_stb_img_bg != NULL) {
                        lv_image_set_src(s_stb_img_bg, &s_bg_dsc[i]);
                        lv_obj_remove_flag(s_stb_img_bg, LV_OBJ_FLAG_HIDDEN);
                    }
                } else {
                    lv_image_set_src(s_img_bg, &s_bg_dsc[i]);
                    lv_obj_remove_flag(s_img_bg, LV_OBJ_FLAG_HIDDEN);
                }
            }
            lvgl_port_unlock();
            ESP_LOGI(TAG, "background %d decoded", i);
        } else {
            ESP_LOGW(TAG, "background %d decode failed: %d", i, (int)err);
        }
        /* 让出 CPU，避免连续三张解码拖慢解码/UI 任务 */
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    task_psram_delete_self();
}

/* ------------------------------------------------------------------ */
/* 数据读取与刷新                                                      */
/* ------------------------------------------------------------------ */

static void wf_read_rtc(void)
{
    rtc_time_t t;
    if (rtc_get_time(&t) == ESP_OK) {
        s_hour = t.hour;
        s_min = t.minute;
        s_sec = t.second;
        s_year = t.year;
        s_month = t.month;
        s_day = t.day;
        s_rtc_ok = true;
    } else {
        s_rtc_ok = false;
    }
}

static void wf_refresh_time_labels(void)
{
    char buf[16];
    if (s_rtc_ok) {
        snprintf(buf, sizeof(buf), "%02u:%02u", (unsigned)s_hour,
                 (unsigned)s_min);
    } else {
        snprintf(buf, sizeof(buf), "--:--");
    }
    wf_set_label_text_if_changed(s_lbl_time_hm, buf);

    if (s_rtc_ok) {
        snprintf(buf, sizeof(buf), "%02u", (unsigned)s_sec);
    } else {
        snprintf(buf, sizeof(buf), "--");
    }
    wf_set_label_text_if_changed(s_lbl_time_sec, buf);

    /* 黑胶唱机表盘：大号 HH:MM 与独立日期行，直接复用同一份 RTC 快照。 */
    if (s_rtc_ok) {
        snprintf(buf, sizeof(buf), "%02u:%02u", (unsigned)s_hour,
                 (unsigned)s_min);
    } else {
        snprintf(buf, sizeof(buf), "--:--");
    }
    wf_set_label_text_if_changed(s_stb_lbl_time, buf);
    if (s_rtc_ok) {
        snprintf(buf, sizeof(buf), "%04u - %02u - %02u", (unsigned)s_year,
                 (unsigned)s_month, (unsigned)s_day);
    } else {
        snprintf(buf, sizeof(buf), "---- - -- - --");
    }
    wf_set_label_text_if_changed(s_stb_lbl_date, buf);
    wf_stb_refresh_dial();
}

static void wf_refresh_battery(void)
{
    battery_info_t info;
    if (battery_read_info(&info) == ESP_OK && info.available
        && info.percent != 0xFF) {
        s_batt_ok = true;
        s_batt_percent = info.percent;
        /* 插着 USB 或正在充电都算外部供电（健康保护抑制充电时仍显示 EXTERNAL） */
        s_batt_external = info.vbus_present || info.charging;
        char buf[40];
        snprintf(buf, sizeof(buf), "%s %u%% / %.2fV",
                 s_batt_external ? "EXTERNAL" : "INTERNAL",
                 (unsigned)info.percent, (double)info.vbat_mv / 1000.0);
        wf_set_label_text_if_changed(s_lbl_batt, buf);
    } else {
        s_batt_ok = false;
        s_batt_external = false;
        wf_set_label_text_if_changed(s_lbl_batt, "INTERNAL --");
    }

    wf_update_mode();
}

static void wf_refresh_music(void)
{
    player_controller_status_t st;
    player_controller_get_status(&st);

    /* 只在播放状态显示歌曲信息；暂停/停止/无曲目时直接隐藏，
       不再显示 AUDIO // PAUSED 或待机文案。 */
    const bool playing = (st.playing == MP3_STATE_PLAYING) && st.has_song;
    if (!playing) {
        lv_obj_add_flag(s_lbl_song_title, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_lbl_song_tag, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    /* 与正在播放页标题栏（now_playing.c）一致：优先元数据标题，无则回退
       文件名，并去掉音频扩展名 */
    char title_buf[sizeof(st.song_name)];
    playlist_song_display_name(st.title[0] ? st.title : st.song_name,
                               title_buf, sizeof(title_buf));
    if (title_buf[0] == '\0') {
        lv_obj_add_flag(s_lbl_song_title, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_lbl_song_tag, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    wf_set_label_text_if_changed(s_lbl_song_tag, "AUDIO // NOW PLAYING");
    wf_set_label_text_if_changed(s_lbl_song_title, title_buf);
    lv_obj_remove_flag(s_lbl_song_title, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_lbl_song_tag, LV_OBJ_FLAG_HIDDEN);
}

static void wf_reset_chart(void)
{
    if (s_chart_sync == NULL || s_ser_wave_a == NULL || s_ser_wave_b == NULL) {
        return;
    }
    int32_t *ya = lv_chart_get_y_array(s_chart_sync, s_ser_wave_a);
    int32_t *yb = lv_chart_get_y_array(s_chart_sync, s_ser_wave_b);
    if (ya != NULL && yb != NULL) {
        for (int i = 0; i < WF_WAVE_POINTS; i++) {
            ya[i] = 50;
            yb[i] = 50;
        }
    }
    lv_chart_refresh(s_chart_sync);
}

/* 50ms 更新一次波形与同步率：晃动越剧烈振幅越大，紧急态叠加高频畸变。
   直接写 chart 的 y 数组（60 点整屏扫描），比逐点 next_value 更省 CPU。 */
static void wf_update_waveform(void)
{
    float acc[3];
    float motion = 0.0f;

    if (imu_read_accel_g(acc)) {
        const float mag = sqrtf(acc[0] * acc[0] + acc[1] * acc[1]
                                 + acc[2] * acc[2]);
        /* 合加速度模长静止约 1g，与朝向无关；高通变化量即晃动强度 */
        motion = fabsf(mag - 1.0f);
    }
    /* 运动强度包络（约 0.2s 时间常数），抖动不直接跳字 */
    s_imu_env = s_imu_env * 0.75f + motion * 0.25f;
    float pct = s_imu_env * 160.0f;
    if (pct < 1.5f) {
        pct = 0.0f;
    }
    if (pct > 100.0f) {
        pct = 100.0f;
    }
    s_imu_pct += (pct - s_imu_pct) * 0.5f;

    char buf[12];
    snprintf(buf, sizeof(buf), "%.1f%%", (double)s_imu_pct);
    wf_set_label_text_if_changed(s_lbl_sync_val, buf);

    s_wave_phase += 0.25f;
    if (s_wave_phase > 600.0f) {
        s_wave_phase -= 600.0f;         /* 防止长时间累加后 float 精度下降 */
    }
    /* 与 block.txt 一致：静止时振幅 22，晃动越强越大，最大 45 */
    float amp = 22.0f + s_imu_env * 35.0f;
    if (amp > 45.0f) {
        amp = 45.0f;
    }

    int32_t *ya = lv_chart_get_y_array(s_chart_sync, s_ser_wave_a);
    int32_t *yb = lv_chart_get_y_array(s_chart_sync, s_ser_wave_b);
    if (ya == NULL || yb == NULL) {
        return;
    }
    for (int i = 0; i < WF_WAVE_POINTS; i++) {
        const float x = (float)i * 0.22f + s_wave_phase;
        float va;
        float vb;
        if (s_mode == WF_MODE_EMERGENCY) {
            /* 警报态：正弦叠加高频谐波，呈现锯齿感 */
            va = 50.0f + sinf(x) * amp + sinf(x * 4.5f) * 12.0f;
            vb = 50.0f + cosf(x * 1.3f) * (amp * 0.7f);
        } else {
            va = 50.0f + sinf(x) * amp;
            vb = 50.0f + sinf(x + 1.2f) * (amp * 0.85f);
        }
        if (va < 0.0f) va = 0.0f;
        if (va > 100.0f) va = 100.0f;
        if (vb < 0.0f) vb = 0.0f;
        if (vb > 100.0f) vb = 100.0f;
        ya[i] = (int32_t)(va + 0.5f);
        yb[i] = (int32_t)(vb + 0.5f);
    }
    lv_chart_refresh(s_chart_sync);
}

/* ------------------------------------------------------------------ */
/* 锁定 / 解锁                                                         */
/* ------------------------------------------------------------------ */

static void wf_do_lock(void)
{
    if (s_locked) {
        return;
    }
    s_locked = true;

    /* 显示覆盖层并移到最上层（设置菜单等懒加载对象可能晚于本层创建） */
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_root);

    power_service_set_clock_locked(true);
    (void)imu_set_active(true);

    s_lock_show_us = esp_timer_get_time();
    s_screen_off_requested = false;
    s_request_activity = false;
    s_tick_count = 0;

    /* 初始数据 */
    wf_read_rtc();
    wf_refresh_time_labels();
    /* 保留用户在设置页选择的待机风格；低电量紧急态仍由 wf_refresh_battery 优先覆盖。 */
    s_mode = WF_MODE_NORMAL;
    wf_apply_mode();
    wf_refresh_battery();       /* 低电量时这里会切到 EMERGENCY */

    wf_refresh_music();

    /* 波形复位为静止基线 */
    s_imu_env = 0.0f;
    s_imu_pct = 0.0f;
    s_wave_phase = 0.0f;
    wf_set_label_text_if_changed(s_lbl_sync_val, "0.0%");
    wf_reset_chart();

    ESP_LOGI(TAG, "lock screen shown (clock face)");
}

static void wf_do_unlock(void)
{
    if (!s_locked) {
        return;
    }
    s_locked = false;
    s_screen_off_requested = false;
    s_request_activity = false;
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
    power_service_set_clock_locked(false);
    power_service_note_activity();
    (void)imu_set_active(false);
    ESP_LOGI(TAG, "unlocked");
}

static void wf_tick_cb(lv_timer_t *timer)
{
    (void)timer;

    /* 先处理跨任务请求 */
    if (s_request_unlock) {
        s_request_unlock = false;
        s_request_lock = false;
        wf_do_unlock();
        return;
    }
    if (s_request_lock) {
        s_request_lock = false;
        if (!s_locked) {
            wf_do_lock();
        }
    }
    if (s_request_activity) {
        s_request_activity = false;
        if (s_locked) {
            wf_reset_display_timer();
        }
    }
    if (!s_locked) {
        return;
    }

    s_tick_count++;
    if (s_tick_count % WF_TIME_REFRESH_TICKS == 0) {
        wf_read_rtc();
        wf_refresh_time_labels();
    }
    if (s_tick_count % WF_BATT_REFRESH_TICKS == 0) {
        wf_refresh_battery();
    }
    if (s_tick_count % WF_MUSIC_REFRESH_TICKS == 0) {
        wf_refresh_music();
    }

    wf_update_waveform();

    /* 时钟显示超时：正常 15 分钟；暂停播放时 10 分钟。请求 power_service
       熄屏（保持锁屏），并关闭 IMU 省电。 */
    const bool paused = (mp3_player_get_state() == MP3_STATE_PAUSED);
    const int64_t limit_us = paused ? WF_PAUSED_SCREEN_OFF_US
                                    : WF_LOCK_SCREEN_OFF_US;
    if (!s_screen_off_requested
        && esp_timer_get_time() - s_lock_show_us >= limit_us) {
        s_screen_off_requested = true;
        (void)imu_set_active(false);
        ESP_LOGI(TAG, "clock shown for %d min%s -> screen off (stay locked)",
                 paused ? 10 : 15, paused ? " (paused)" : "");
        power_service_request_screen_off();
    }
}

/* ------------------------------------------------------------------ */
/* 创建                                                                */
/* ------------------------------------------------------------------ */

void watchface_create(void)
{
    if (s_created) {
        return;
    }
    s_created = true;
    /* 待机表盘风格由全局配置恢复；低电紧急态仍由 wf_update_mode 优先覆盖。 */
    s_clock_style = config_store_get_clock_style_v2();
    if (s_clock_style >= WATCHFACE_STYLE_COUNT) {
        s_clock_style = WATCHFACE_STYLE_STANDBY;
    }

    /* 覆盖层：铺满 460×460 的纯黑不透明层，挂在当前活动屏幕上最上层；
       进入锁屏时还会 move_foreground（懒加载的设置菜单可能更晚创建）。 */
    s_root = lv_obj_create(lv_scr_act());
    lv_obj_set_pos(s_root, 0, 0);
    lv_obj_set_size(s_root, WF_BG_W, WF_BG_H);
    lv_obj_set_style_bg_color(s_root, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_root, 0, 0);
    lv_obj_set_style_radius(s_root, 0, 0);
    lv_obj_set_style_pad_all(s_root, 0, 0);
    lv_obj_set_style_outline_width(s_root, 0, 0);
    lv_obj_set_style_shadow_width(s_root, 0, 0);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(s_root, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_root, wf_screen_click_cb, LV_EVENT_CLICKED, NULL);
    /* 初始隐藏：只有进入锁屏才显示 */
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);

    /* [层 0] 整张底图（先创建，处于最底层；初始无源并隐藏，后台解码完成后显示） */
    s_img_bg = lv_image_create(s_root);
    lv_obj_set_pos(s_img_bg, 0, 0);
    lv_obj_set_size(s_img_bg, WF_BG_W, WF_BG_H);
    lv_obj_set_style_bg_opa(s_img_bg, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_img_bg, 0, 0);
    lv_obj_set_style_pad_all(s_img_bg, 0, 0);
    lv_obj_add_flag(s_img_bg, LV_OBJ_FLAG_HIDDEN);
    wf_make_passive(s_img_bg);

    /* [层 1] 底图旧文字遮罩（黑色不透明小矩形） */
    wf_create_mask(s_root, &s_mask_digits);
    wf_create_mask(s_root, &s_mask_batt);

    /* 觉醒态的顶部绿色电量条（盖住底图旧 SYNC 条，黑字反显） */
    s_batt_pill = lv_obj_create(s_root);
    lv_obj_set_style_bg_color(s_batt_pill, lv_color_hex(0x39FF14), 0);
    lv_obj_set_style_bg_opa(s_batt_pill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_batt_pill, 0, 0);
    lv_obj_set_style_radius(s_batt_pill, 12, 0);
    lv_obj_set_style_pad_all(s_batt_pill, 0, 0);
    lv_obj_set_style_outline_width(s_batt_pill, 0, 0);
    lv_obj_set_style_shadow_width(s_batt_pill, 0, 0);
    lv_obj_add_flag(s_batt_pill, LV_OBJ_FLAG_HIDDEN);
    wf_make_passive(s_batt_pill);

    /* [层 2] 顶部电量/电压 (Oswald 13px，固定宽度居中，对准右上状态框) */
    s_lbl_batt = lv_label_create(s_root);
    lv_obj_set_style_text_font(s_lbl_batt, &font_oswald_bold_13, 0);
    lv_obj_set_style_text_align(s_lbl_batt, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_lbl_batt, "INTERNAL 88% / 4.18V");
    lv_obj_set_width(s_lbl_batt, 136);
    wf_make_passive(s_lbl_batt);

    /* [层 3] 主时钟：暗色 88:88 底衬 + 亮色时:分，叠在底图幽灵数字正上方 */
    s_lbl_time_bg = lv_label_create(s_root);
    lv_label_set_text(s_lbl_time_bg, "88:88");
    wf_make_passive(s_lbl_time_bg);

    s_lbl_time_hm = lv_label_create(s_root);
    lv_label_set_text(s_lbl_time_hm, "04:59");
    wf_make_passive(s_lbl_time_hm);

    /* [层 4] 右上秒框 (DSEG7 44px) */
    s_lbl_time_sec = lv_label_create(s_root);
    lv_obj_set_style_text_font(s_lbl_time_sec, &font_dseg7_bold_44, 0);
    lv_label_set_text(s_lbl_time_sec, "32");
    wf_make_passive(s_lbl_time_sec);

    /* [层 5] 同步率百分比（右对齐，对准波形框右上方） */
    s_lbl_sync_val = lv_label_create(s_root);
    lv_obj_set_style_text_font(s_lbl_sync_val, &font_oswald_bold_18, 0);
    lv_obj_set_style_text_align(s_lbl_sync_val, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_text(s_lbl_sync_val, "0.0%");
    lv_obj_set_width(s_lbl_sync_val, 70);
    wf_make_passive(s_lbl_sync_val);

    /* [层 6] 波形区歌曲信息：状态微标 + 歌曲名。仅播放时显示，初始隐藏；
       歌名固定为波形框宽度，超长时 LVGL 循环滚动显示。 */
    s_lbl_song_tag = lv_label_create(s_root);
    lv_obj_set_style_text_font(s_lbl_song_tag, &font_oswald_bold_13, 0);
    lv_obj_set_style_text_align(s_lbl_song_tag, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(s_lbl_song_tag, "");
    lv_obj_set_width(s_lbl_song_tag, 380);
    lv_obj_add_flag(s_lbl_song_tag, LV_OBJ_FLAG_HIDDEN);
    wf_make_passive(s_lbl_song_tag);

    s_lbl_song_title = lv_label_create(s_root);
    lv_label_set_long_mode(s_lbl_song_title, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(s_lbl_song_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_lbl_song_title, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_transform_scale_x(s_lbl_song_title, WF_SONG_TITLE_SCALE, 0);
    lv_obj_set_style_transform_scale_y(s_lbl_song_title, WF_SONG_TITLE_SCALE, 0);
    lv_obj_set_style_transform_pivot_x(s_lbl_song_title, 0, 0);
    lv_obj_set_style_transform_pivot_y(s_lbl_song_title, 0, 0);
    lv_label_set_text(s_lbl_song_title, "");
    lv_obj_set_width(s_lbl_song_title, 380);
    lv_obj_add_flag(s_lbl_song_title, LV_OBJ_FLAG_HIDDEN);
    wf_make_passive(s_lbl_song_title);

    /* [层 6] 透明双通道示波器：背景全透明；歌曲文字创建后会被移到它的上层 */
    s_chart_sync = lv_chart_create(s_root);
    lv_obj_set_style_bg_opa(s_chart_sync, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_chart_sync, 0, 0);
    lv_obj_set_style_radius(s_chart_sync, 0, 0);
    lv_obj_set_style_pad_all(s_chart_sync, 0, 0);
    lv_chart_set_type(s_chart_sync, LV_CHART_TYPE_LINE);
    lv_chart_set_point_count(s_chart_sync, WF_WAVE_POINTS);
    lv_chart_set_range(s_chart_sync, LV_CHART_AXIS_PRIMARY_Y, 0, 100);
    lv_chart_set_div_line_count(s_chart_sync, 0, 0);
    lv_obj_set_style_width(s_chart_sync, 0, LV_PART_INDICATOR);
    lv_obj_set_style_height(s_chart_sync, 0, LV_PART_INDICATOR);
    lv_obj_set_style_line_width(s_chart_sync, 3, LV_PART_ITEMS);
    wf_make_passive(s_chart_sync);

    s_ser_wave_a = lv_chart_add_series(s_chart_sync, lv_color_hex(0xFF6200),
                                       LV_CHART_AXIS_PRIMARY_Y);
    s_ser_wave_b = lv_chart_add_series(s_chart_sync, lv_color_hex(0x39FF14),
                                       LV_CHART_AXIS_PRIMARY_Y);

    /* [最上层] 歌曲信息盖在波形线之上 */
    lv_obj_move_foreground(s_lbl_song_title);
    lv_obj_move_foreground(s_lbl_song_tag);

    /* 新增黑胶唱机表盘置于最上层；默认隐藏，切到该风格时显示。 */
    wf_create_standby_ui();
    wf_apply_mode();

    /* 隐藏状态下定时器也要跑（处理跨任务请求）；只有 s_locked 时才刷新数据 */
    lv_timer_create(wf_tick_cb, WF_TICK_MS, NULL);

    /* 后台解码三张底图（PSRAM 栈、Core1；完成后自删） */
    BaseType_t ok = task_create_psram_stack(wf_bg_decode_task, "wf_bg",
                                            8 * 1024, NULL, 2, NULL, 1);
    if (ok != pdPASS) {
        ESP_LOGW(TAG, "background decode task create failed; bg stays black");
    }

    ESP_LOGI(TAG, "watchface created (hidden)");
}

void watchface_request_lock(void)
{
    s_request_lock = true;
}

void watchface_request_unlock(void)
{
    s_request_unlock = true;
}

void watchface_note_activity(void)
{
    s_request_activity = true;
}

bool watchface_is_locked(void)
{
    return s_locked;
}

bool watchface_get_awake_style(void)
{
    return s_clock_style == WATCHFACE_STYLE_AWAKENING;
}

void watchface_set_awake_style(bool awakening)
{
    watchface_set_style(awakening ? WATCHFACE_STYLE_AWAKENING
                                  : WATCHFACE_STYLE_NORMAL);
}

uint8_t watchface_get_style(void)
{
    return s_clock_style;
}

void watchface_set_style(uint8_t style)
{
    if (style >= WATCHFACE_STYLE_COUNT) {
        style = WATCHFACE_STYLE_STANDBY;
    }
    s_clock_style = style;
    config_store_set_clock_style_v2(style);
    wf_update_mode();
}
