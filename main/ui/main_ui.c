#include "ui/main_ui.h"

#include "core/fonts/system_font.h"
#include "core/hardware/audio/audio.h"
#include "core/hardware/audio/cs43131.h"
#include "core/hardware/audio/harmonia_spectrum.h"
#include "core/hardware/audio/mp3_player.h"
#include "core/hardware/battery.h"
#include "core/hardware/bt/bt_service.h"
#include "core/hardware/display.h"
#include "core/hardware/rtc.h"
#include "core/music/lyrics.h"
#include "core/player/player_controller.h"
#include "core/storage/bt_store.h"
#include "core/storage/config_store.h"
#include "core/storage/playlist.h"
#include "core/storage/song_sort.h"
#include "core/system/fw_switch.h"
#include "core/utils/boot_trace.h"
#include "core/utils/power_service.h"
#include "core/utils/sleep_timer.h"
#include "ui/app.h"
#include "ui/harmonia_fonts/harmonia_fonts.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"
static const char *TAG = "harmonia_ui";


/*
 * Harmonia Grid 4.0（FakePodNano 460×460）
 *
 * 视觉：暖纸底、墨黑网格、信号橙只用于频谱帽/播放头/当前项等少量焦点。
 * 架构：主界面的静态骨架与频谱/波形直接写一块 RGB565 全屏画布，并只失效
 *       频谱/波形所在的局部区域（等价于参考图的单块频谱画布，不额外占内存）；
 *       文字、按钮是 LVGL 对象。频谱按 33ms 逐帧做 Q4 定点平滑与峰值帽重力，
 *       浮点 FFT 仍在 LVGL 定时器里消费音频快照，音频线程只写环形缓冲。
 * 浮层：控制中心 / 曲库抽屉 / 全屏歌词 / 设置九宫格 / 待机表盘均由
 *       main_ui 自建，使用真实播放器、曲库、歌词、音量、亮度 API。
 */

#define HW 460
#define HH 460

#define HC_PAPER       0xEDEBE7u
#define HC_SECONDARY   0xDCD8D0u
#define HC_INK         0x131211u
#define HC_ORANGE      0xF04E1Fu
#define HC_MUTED       0xB5B1AAu
#define HC_MID_GREY    0x77736Du
#define HC_NEAR_INK    0x4A4844u

/*
 * 主屏顶栏：格式列变宽以容纳“24bit/176.4kHz”，歌曲列仍留到电量分隔线。
 * 格式与标题以 1.5 倍显示（16px→24px），底部两行（码率/采样率、TRACK）
 * 使用同一字体并共用 y=67，做到各自区域底部纵向对齐。
 */
#define TOP_FMT_X             10
#define TOP_FMT_W             118
#define TOP_FMT_DIVIDER_X     134
#define TOP_SONG_X            144
#define TOP_SONG_W            232
#define TOP_BAT_X             390
#define TOP_BAT_DIVIDER_X     384
#define TOP_INFO_MAIN_Y       32
#define TOP_INFO_DETAIL_Y     67
#define TOP_INFO_ZOOM         384
#define TOP_SONG_TEXT_W       ((TOP_SONG_W * 256) / TOP_INFO_ZOOM)
/* 14px 等宽时间数字放大 30%（256×1.30≈333），以文字中心为缩放锚点。 */
#define TIME_FONT_ZOOM        333

#define HC565(v) ((uint16_t)(((((uint32_t)(v) >> 16) & 0xF8u) << 8) | \
                             ((((uint32_t)(v) >> 8) & 0xFCu) << 3) | \
                             (((uint32_t)(v) & 0xF8u) >> 3)))

#define ROW_H          53
#define LIB_ROWS       9
#define SPEC_BARS      26
#define WAVE_SEGS      24
/* 中央频谱跟随 33ms 主定时器逐帧刷新；底部波形仍按 220ms 步进。 */
#define WAVE_STEP_MS   220u
/* 频谱有效区：局部 428×180，底边全屏 y=272；26 根柱与 7px 橙帽都在此区内。 */
#define SPEC_AREA_X      16
#define SPEC_AREA_Y      94
#define SPEC_AREA_W      428
#define SPEC_AREA_H      180
#define SPEC_BASELINE_Y  272
#define SPEC_BAR_W       11
#define SPEC_BAR_MIN_H   4
#define SPEC_BAR_H_RANGE 158
#define SPEC_CAP_H       7
#define SPEC_CAP_GAP     10
/* Q4 定点（×16）：上升每帧追 7/16，回落取 3/16，峰值帽每帧加速度 +3/16px。 */
#define SPEC_ATTACK_NUM  7
#define SPEC_RELEASE_NUM 3
#define SPEC_GRAVITY_Q4  3
/* 曲库抽屉：页签置顶后给列表/自定义滚动条/动态字母轨让出完整高度。 */
#define LIB_W                 404
#define LIB_TAB_H             46
#define LIB_BODY_Y            LIB_TAB_H
#define LIB_BODY_H            (HH - LIB_BODY_Y)
#define LIB_LIST_W            350
#define LIB_SCROLL_HIT_X      348
#define LIB_SCROLL_HIT_W      19
#define LIB_SCROLL_TRACK_X    352
#define LIB_SCROLL_TRACK_Y    50
#define LIB_SCROLL_TRACK_W    12
#define LIB_SCROLL_TRACK_H    404
#define LIB_THUMB_MIN_H       28
#define LIB_ALPHA_X           368
#define LIB_ALPHA_Y           52
#define LIB_ALPHA_W           36
#define LIB_ALPHA_H           (HH - LIB_ALPHA_Y - 4)
#define LIB_ALPHA_MAX         18
/*
 * 频谱脚注删除后，把分隔线、波形进度与时间整组上移 12px。原进度带
 * （分隔线 y=298 到控制栏 y=360）高 62px，12px 约等于其高度的 20%；
 * 波形与分隔线之间仍保留原来的 6px 间距。
 */
#define PROGRESS_SEP_Y        286
/* 底部波形与播放控制：画布、标签与寻址热区使用同一组坐标。 */
#define WAVE_AREA_X           12
#define WAVE_AREA_Y           292
#define WAVE_AREA_W           440
#define WAVE_AREA_H           32
#define WAVE_AXIS_Y           308
#define PLAY_BAR_Y            360
/* 播放控制簇扩展到 x=344；右侧留给音量读数，二者之间保留竖线。 */
#define PLAY_VOL_DIVIDER_X    344
/*
 * 三个播放按钮共用一个水平中轴，并由透明热区改为带墨黑实线边框的可点击
 * 方框。两侧 70px、中央 84px（精确大 20%）；横向间距与左右留白均为
 * 17/43px，纵向以 y=410 为中轴，方框都落在 y=360 的控制栏内。
 */
#define PLAY_BTN_CENTER_Y     410
#define PLAY_BTN_SIDE         70
#define PLAY_BTN_CENTER_SIDE  84
/*
 * 边缘抽屉：位移与松手判定统一按 460px 行程；跟手时抽屉原点按 1:1 跟随。
 * 正向打开沿用 130px 提交阈值；已展开后的反向推回按参考参数：
 * 距反向边缘 55px 内只需 3px 即可捕获（其余位置仍可任意起手，6px 起步），
 * 推回超过 115px 松手关闭（180ms），不足 115px 160ms 弹回完全展开。
 */
#define SHEET_EDGE_SLOP          6
#define SHEET_FORWARD_COMMIT_PX  130
#define SHEET_BACK_HOTZONE       55
#define SHEET_BACK_HOTZONE_SLOP  3
#define SHEET_BACK_COMMIT_PX     115
#define SHEET_SETTLE_MS          180u
#define SHEET_BACK_BOUNCE_MS     160u
#define SHEET_BACK_CLOSE_MS      180u
#define SHEET_CLOSE_MS           220u
#define SHEET_TRAVEL             HW

typedef enum {
    PAGE_MAIN = 0,
    PAGE_CONTROL,
    PAGE_LIBRARY,
    PAGE_LYRICS,
    PAGE_SETTINGS,
    PAGE_STANDBY,
} harmonia_page_t;

typedef enum {
    SHEET_NONE = 0,
    SHEET_CONTROL,
    SHEET_LIBRARY,
    SHEET_LYRICS,
} sheet_kind_t;

/* ------------------------------------------------------------------ */
/* 主界面 / 定时器共享状态                                             */
/* ------------------------------------------------------------------ */
static lv_obj_t *s_main;
static lv_obj_t *s_canvas;
static lv_timer_t *s_tick_timer;
static uint16_t *s_canvas_buf;
static uint16_t *s_static_buf;
static bool s_ui_visible = true;
static harmonia_page_t s_page = PAGE_MAIN;

static lv_obj_t *s_lbl_fmt_main;
static lv_obj_t *s_lbl_fmt_sub;
static lv_obj_t *s_lbl_title;
static lv_obj_t *s_lbl_track;
static lv_obj_t *s_lbl_side_main;
static lv_obj_t *s_lbl_vol_big;
static lv_obj_t *s_lbl_play_icon;
static lv_obj_t *s_lbl_time_cur;
static lv_obj_t *s_lbl_time_rem;

static player_controller_status_t s_status;
static bool s_status_force = true;
static uint32_t s_last_status_ms;
static uint32_t s_last_battery_ms;

_Static_assert(HARMONIA_SPEC_BARS == SPEC_BARS, "频谱柱数量必须与数据源一致");
static uint8_t s_spec_target[SPEC_BARS];
/* 柱高与帽高用 Q4 定点保存，避免 26 根柱每帧浮点除法和像素台阶。 */
static int16_t s_spec_cur_q4[SPEC_BARS];
static int16_t s_spec_cap_q4[SPEC_BARS];
static int16_t s_spec_cap_vel_q4[SPEC_BARS];
static int s_spec_last_h[SPEC_BARS];
static int s_spec_last_cap[SPEC_BARS];
static bool s_spec_init;
static uint32_t s_last_wave_ms;
/* UI 专用采样镜像：放 PSRAM，内部 RAM 留给音频与 DMA；仅在 LVGL 任务读写。 */
static EXT_RAM_BSS_ATTR float s_pcm_snapshot[512];
static uint32_t s_spec_epoch;
static bool s_was_playing;
static bool s_wave_force;

/* 手势、浮层与 Toast：抽屉进度 0=完全收起，460=完全展开。 */
static bool s_sheet_armed;
static bool s_sheet_dragging;
static bool s_sheet_from_main;
static bool s_sheet_back_hotzone;
static bool s_sheet_animating;
static bool s_sheet_anim_closing;
static sheet_kind_t s_sheet_drag_kind;
static sheet_kind_t s_sheet_anim_kind;
static int s_sheet_progress;
static lv_point_t s_sheet_touch_start;
static lv_indev_t *s_sheet_indev;
static lv_obj_t *s_overlay;
static lv_obj_t *s_confirm;
static lv_obj_t *s_toast;
static uint32_t s_toast_until;

/* 控制中心 */
static lv_obj_t *s_cc_time;
static lv_obj_t *s_cc_date;
static lv_obj_t *s_cc_bat;
static lv_obj_t *s_cc_param_val[3];
static lv_obj_t *s_cc_bar_lbl[2];
static lv_obj_t *s_cc_seg[2][20];
static lv_obj_t *s_cc_val[4];
static uint32_t s_cc_last_clock_s;
/* 控制中心滑条的横向拖拽状态：竖向滑动要让位给抽屉收回手势。 */
static int s_cc_slider_active = -1;
static lv_point_t s_cc_slider_start;
static bool s_cc_slider_horizontal;
static bool s_cc_slider_dirty;

/* 曲库抽屉 */
static lv_obj_t *s_lib_list;
static lv_obj_t *s_lib_spacer;
static lv_obj_t *s_lib_empty;
static lv_obj_t *s_lib_tab[2];
static lv_obj_t *s_lib_tab_lbl[2];
static lv_obj_t *s_lib_row[LIB_ROWS];
static lv_obj_t *s_lib_row_num[LIB_ROWS];
static lv_obj_t *s_lib_row_title[LIB_ROWS];
static lv_obj_t *s_lib_row_tag[LIB_ROWS];
static int8_t s_lib_row_kind[LIB_ROWS]; /* 0=目录, 1=歌曲 */
static uint32_t s_lib_row_idx[LIB_ROWS];
static uint8_t s_lib_tab_idx;
static uint32_t s_lib_first = UINT32_MAX;
static bool s_lib_updating;
static lv_obj_t *s_lib_scroll_track;
static lv_obj_t *s_lib_scroll_thumb;
static lv_obj_t *s_lib_scroll_hit;
static lv_obj_t *s_lib_alpha_hit;
static lv_obj_t *s_lib_alpha_lbl[LIB_ALPHA_MAX];
static char s_lib_alpha_key[LIB_ALPHA_MAX];
static uint32_t s_lib_alpha_first[LIB_ALPHA_MAX];
static uint8_t s_lib_alpha_count;
static int8_t s_lib_alpha_active = -1;
static bool s_lib_alpha_touching;
static int32_t s_lib_scroll_max;
static int32_t s_lib_thumb_h;
static int32_t s_lib_thumb_y;
static int32_t s_lib_scroll_grab_y;
static bool s_lib_scroll_dragging;

/* 全屏歌词：不保留顶部歌名栏，整屏作为 424×460 的滚动视口。 */
#define LYR_ROWS 11
#define LYR_CENTER_ROW (LYR_ROWS / 2)
#define LYR_VIEW_X 16
#define LYR_VIEW_Y 0
#define LYR_VIEW_W 424
#define LYR_VIEW_H HH
#define LYR_CENTER_Y (LYR_VIEW_H / 2)
/* 参考稿要求同一句的中英文仅隔 2px，相邻两句之间留 18px 呼吸感。 */
#define LYR_ITEM_GAP 18
#define LYR_WRAP_LINE_SPACE 2
/* 歌词解析上限为每条原始行 2048 字节；合并双行再留 3 字节分隔符和结尾 NUL。 */
#define LYR_TEXT_BUF_CAP (LYRICS_LINE_MAX_BYTES * 2 + 4)
static lv_obj_t *s_lyr_row[LYR_ROWS];
static lv_obj_t *s_lyr_scroll;
static lv_obj_t *s_lyr_message;
static lv_obj_t *s_lyr_tick_l;
static lv_obj_t *s_lyr_tick_r;
/* 放 PSRAM：容纳最大双行歌词，避免把 4KB 临时缓冲压到 LVGL 任务栈上。 */
static char *s_lyr_text_buf;
static uint32_t s_lyr_last_gen = UINT32_MAX;
static int32_t s_lyr_last_idx = -999;
static int32_t s_lyr_last_state = -999;
static int32_t s_lyr_window_start = -1;
static uint32_t s_lyr_window_count;

/* 设置九宫格 */
static lv_obj_t *s_set_val[9];

/* 待机表盘 */
static lv_obj_t *s_std_time;
static lv_obj_t *s_std_date;
static lv_obj_t *s_std_bat;
static lv_obj_t *s_std_dot;
static uint32_t s_std_last_sec = UINT32_MAX;

static void settings_open(void);
static void standby_open(void);

/* ------------------------------------------------------------------ */
/* 基础 UI 工具                                                        */
/* ------------------------------------------------------------------ */
static lv_color_t cc(uint32_t hex)
{
    return lv_color_hex(hex);
}

static void label_set_if_changed(lv_obj_t *label, const char *text)
{
    if (label == NULL || text == NULL) {
        return;
    }
    const char *cur = lv_label_get_text(label);
    if (cur == NULL || strcmp(cur, text) != 0) {
        lv_label_set_text(label, text);
    }
}

static lv_obj_t *label_make(lv_obj_t *parent, int x, int y, int w,
                            const char *text, const lv_font_t *font,
                            uint32_t color, bool ellipsis, lv_text_align_t align)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, text != NULL ? text : "");
    lv_obj_set_pos(l, x, y);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, cc(color), 0);
    lv_obj_set_style_text_align(l, align, 0);
    if (w > 0) {
        lv_obj_set_width(l, w);
    }
    if (ellipsis) {
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    }
    return l;
}

/* 装饰用的不透明矩形；不可点击，触摸事件透传给底层热区/根对象。 */
static lv_obj_t *deco_rect(lv_obj_t *parent, int x, int y, int w, int h,
                           uint32_t color, bool circle)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, cc(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    if (circle) {
        lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
    }
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *deco_ring(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_color(o, cc(color), 0);
    lv_obj_set_style_border_width(o, 2, 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *hit_area(lv_obj_t *parent, int x, int y, int w, int h,
                          lv_event_cb_t cb, void *user_data)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    if (cb != NULL) {
        lv_obj_add_event_cb(o, cb, LV_EVENT_CLICKED, user_data);
    }
    return o;
}

/* 播放控制按钮：透明底、方形墨黑实线框，整个方框都是可点击区域。 */
static lv_obj_t *solid_square_button(lv_obj_t *parent, int x, int y, int side,
                                     lv_event_cb_t cb)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, side, side);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_set_style_border_width(o, 1, 0);
    lv_obj_set_style_border_color(o, cc(HC_INK), 0);
    lv_obj_set_style_border_opa(o, LV_OPA_COVER, 0);
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(o, cb, LV_EVENT_CLICKED, NULL);
    return o;
}

static void hline(lv_obj_t *p, int x, int y, int w)
{
    deco_rect(p, x, y, w, 1, HC_INK, false);
}

static void vline(lv_obj_t *p, int x, int y, int h)
{
    deco_rect(p, x, y, 1, h, HC_INK, false);
}

static void make_overlay(void)
{
    s_overlay = lv_obj_create(lv_scr_act());
    lv_obj_remove_style_all(s_overlay);
    lv_obj_set_pos(s_overlay, 0, 0);
    lv_obj_set_size(s_overlay, HW, HH);
    lv_obj_set_style_bg_color(s_overlay, cc(HC_PAPER), 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE);
    /* 不隐藏底层主屏：滑动过程中抽屉下面必须持续露出播放界面。 */
}

/* 给整棵子树打开事件冒泡，让根对象能统一识别任意位置起手的抽屉手势。 */
static void events_bubble_recursive(lv_obj_t *obj)
{
    if (obj == NULL) {
        return;
    }
    uint32_t count = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < count; ++i) {
        lv_obj_t *child = lv_obj_get_child(obj, i);
        lv_obj_add_flag(child, LV_OBJ_FLAG_EVENT_BUBBLE);
        events_bubble_recursive(child);
    }
}

static void overlay_clear_refs(void)
{
    s_cc_time = NULL;
    s_cc_date = NULL;
    s_cc_bat = NULL;
    s_cc_param_val[0] = s_cc_param_val[1] = s_cc_param_val[2] = NULL;
    s_cc_bar_lbl[0] = s_cc_bar_lbl[1] = NULL;
    for (int i = 0; i < 2; ++i) {
        for (int j = 0; j < 20; ++j) {
            s_cc_seg[i][j] = NULL;
        }
    }
    for (int i = 0; i < 4; ++i) {
        s_cc_val[i] = NULL;
    }
    s_lib_list = NULL;
    s_lib_spacer = NULL;
    s_lib_empty = NULL;
    for (int i = 0; i < 2; ++i) {
        s_lib_tab[i] = NULL;
        s_lib_tab_lbl[i] = NULL;
    }
    for (int i = 0; i < LIB_ROWS; ++i) {
        s_lib_row[i] = NULL;
        s_lib_row_num[i] = NULL;
        s_lib_row_title[i] = NULL;
        s_lib_row_tag[i] = NULL;
    }
    s_lib_scroll_track = NULL;
    s_lib_scroll_thumb = NULL;
    s_lib_scroll_hit = NULL;
    s_lib_alpha_hit = NULL;
    for (int i = 0; i < LIB_ALPHA_MAX; ++i) {
        s_lib_alpha_lbl[i] = NULL;
    }
    s_lib_alpha_count = 0;
    s_lib_alpha_active = -1;
    s_lib_alpha_touching = false;
    s_lib_scroll_max = 0;
    s_lib_thumb_h = 0;
    s_lib_thumb_y = 0;
    s_lib_scroll_dragging = false;
    for (int i = 0; i < LYR_ROWS; ++i) {
        s_lyr_row[i] = NULL;
    }
    s_lyr_scroll = NULL;
    s_lyr_message = NULL;
    s_lyr_tick_l = NULL;
    s_lyr_tick_r = NULL;
    s_lyr_window_start = -1;
    s_lyr_window_count = 0;
    for (int i = 0; i < 9; ++i) {
        s_set_val[i] = NULL;
    }
    s_std_time = NULL;
    s_std_date = NULL;
    s_std_bat = NULL;
    s_std_dot = NULL;
}

static void sheet_anim_exec_cb(void *var, int32_t v);
static void lyrics_scroll_anim_exec(void *var, int32_t v);

static void overlay_destroy_only(void)
{
    if (s_confirm != NULL) {
        lv_obj_del(s_confirm);
        s_confirm = NULL;
    }
    if (s_overlay != NULL) {
        lv_anim_delete(s_overlay, sheet_anim_exec_cb);
        /* 歌词滚动动画以内部滚动容器为 var，必须在容器销毁前停掉。 */
        if (s_lyr_scroll != NULL) {
            lv_anim_delete(s_lyr_scroll, lyrics_scroll_anim_exec);
        }
        lv_obj_del(s_overlay);
        s_overlay = NULL;
    }
    s_sheet_armed = false;
    s_sheet_dragging = false;
    s_sheet_from_main = false;
    s_sheet_back_hotzone = false;
    s_sheet_animating = false;
    s_sheet_anim_closing = false;
    s_sheet_drag_kind = SHEET_NONE;
    s_sheet_anim_kind = SHEET_NONE;
    s_sheet_progress = 0;
    s_sheet_indev = NULL;
    s_cc_slider_active = -1;
    s_cc_slider_horizontal = false;
    s_cc_slider_dirty = false;
    overlay_clear_refs();
}

static void overlay_close_to_main(void)
{
    overlay_destroy_only();
    if (s_page == PAGE_LYRICS) {
        power_service_set_lyrics_showing(false);
    }
    s_page = PAGE_MAIN;
    if (s_ui_visible && s_main != NULL) {
        lv_obj_remove_flag(s_main, LV_OBJ_FLAG_HIDDEN);
    }
    s_status_force = true;
    s_spec_init = false;
    s_was_playing = false;
    s_wave_force = true;
}

static int sheet_clamp_progress(int progress)
{
    if (progress < 0) {
        return 0;
    }
    if (progress > SHEET_TRAVEL) {
        return SHEET_TRAVEL;
    }
    return progress;
}

/* 三个抽屉共用进度：0 完全藏在屏外，460 完全展开；仅平移覆盖层，不重排子树。 */
static void sheet_apply_progress(sheet_kind_t kind, int progress)
{
    progress = sheet_clamp_progress(progress);
    s_sheet_progress = progress;
    if (s_overlay == NULL) {
        return;
    }
    int x = 0;
    int y = 0;
    switch (kind) {
    case SHEET_CONTROL:
        y = progress - SHEET_TRAVEL; /* 从顶边下滑 */
        break;
    case SHEET_LIBRARY:
        x = progress - SHEET_TRAVEL; /* 从左边滑入 */
        break;
    case SHEET_LYRICS:
        y = SHEET_TRAVEL - progress; /* 从底边上滑 */
        break;
    default:
        return;
    }
    lv_obj_set_pos(s_overlay, x, y);
}

static void sheet_anim_exec_cb(void *var, int32_t v)
{
    if (s_overlay == NULL || var != (void *)s_overlay) {
        return;
    }
    sheet_apply_progress(s_sheet_anim_kind, (int)v);
}

static void sheet_anim_completed_cb(lv_anim_t *a)
{
    if (a == NULL || s_overlay == NULL || a->var != (void *)s_overlay) {
        return;
    }
    bool closing = s_sheet_anim_closing;
    sheet_kind_t kind = s_sheet_anim_kind;
    s_sheet_animating = false;
    s_sheet_anim_closing = false;
    s_sheet_anim_kind = SHEET_NONE;
    if (closing) {
        /* 动画完成回调前 LVGL 已从活动链表摘除本动画，这里删除覆盖层是安全的。 */
        overlay_close_to_main();
    } else {
        sheet_apply_progress(kind, SHEET_TRAVEL);
    }
}

static void sheet_animate_to(sheet_kind_t kind, int from, int to, uint32_t duration, bool closing)
{
    if (s_overlay == NULL || kind == SHEET_NONE) {
        return;
    }
    lv_anim_delete(s_overlay, sheet_anim_exec_cb);
    s_sheet_animating = true;
    s_sheet_anim_closing = closing;
    s_sheet_anim_kind = kind;
    sheet_apply_progress(kind, from);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_overlay);
    lv_anim_set_exec_cb(&a, sheet_anim_exec_cb);
    lv_anim_set_values(&a, from, sheet_clamp_progress(to));
    lv_anim_set_duration(&a, duration);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_completed_cb(&a, sheet_anim_completed_cb);
    (void)lv_anim_start(&a);
}

/* 点按旧入口关闭抽屉时也走 220ms 收回动画，保证与手势关闭的观感一致。 */
static void sheet_close_animated(void)
{
    if (s_overlay == NULL || s_sheet_dragging || s_sheet_animating) {
        return;
    }
    sheet_kind_t kind = SHEET_NONE;
    if (s_page == PAGE_CONTROL) {
        kind = SHEET_CONTROL;
    } else if (s_page == PAGE_LIBRARY) {
        kind = SHEET_LIBRARY;
    } else if (s_page == PAGE_LYRICS) {
        kind = SHEET_LYRICS;
    }
    if (kind == SHEET_NONE) {
        overlay_close_to_main();
        return;
    }
    sheet_animate_to(kind, s_sheet_progress, 0, SHEET_CLOSE_MS, true);
}

/*
 * 松手时按位移阈值吸附：
 * - 主屏正向打开：progress 超过 130px 留在展开态，否则收回；
 * - 已展开态反向推回：只取消超过 115px 的已拖离距离，推回超过 115px 关闭，
 *   不足 115px（含先推回又向正向推回）用 160ms 平滑弹回完全展开；
 * - 反向推回超过阈值用 180ms 收回。正向/反向都可在同一次按压中来回拖动。
 */
static void sheet_drag_finish(void)
{
    if (!s_sheet_dragging) {
        return;
    }
    sheet_kind_t kind = s_sheet_drag_kind;
    int progress = s_sheet_progress;
    bool from_main = s_sheet_from_main;
    s_sheet_dragging = false;
    s_sheet_from_main = false;
    s_sheet_back_hotzone = false;
    s_sheet_drag_kind = SHEET_NONE;
    s_sheet_indev = NULL;
    if (s_overlay == NULL || kind == SHEET_NONE) {
        return;
    }
    if (from_main) {
        bool open = progress > SHEET_FORWARD_COMMIT_PX;
        sheet_animate_to(kind, progress, open ? SHEET_TRAVEL : 0, SHEET_SETTLE_MS, !open);
        return;
    }
    int pushed_back = SHEET_TRAVEL - progress;
    bool keep_open = pushed_back <= SHEET_BACK_COMMIT_PX;
    sheet_animate_to(kind, progress, keep_open ? SHEET_TRAVEL : 0,
                     keep_open ? SHEET_BACK_BOUNCE_MS : SHEET_BACK_CLOSE_MS, !keep_open);
}

static void sheet_drag_update(int x, int y)
{
    if (!s_sheet_dragging || s_overlay == NULL) {
        return;
    }
    int dx = x - s_sheet_touch_start.x;
    int dy = y - s_sheet_touch_start.y;
    int progress = 0;
    switch (s_sheet_drag_kind) {
    case SHEET_CONTROL:
        progress = s_sheet_from_main ? dy : (SHEET_TRAVEL + dy);
        break;
    case SHEET_LIBRARY:
        progress = s_sheet_from_main ? dx : (SHEET_TRAVEL + dx);
        break;
    case SHEET_LYRICS:
        progress = s_sheet_from_main ? -dy : (SHEET_TRAVEL - dy);
        break;
    default:
        return;
    }
    sheet_apply_progress(s_sheet_drag_kind, progress);
}

/* 底部 Toast：主定时器负责到期删除，避免额外 LVGL timer。 */
static void toast_show(const char *text)
{
    if (s_toast != NULL) {
        lv_obj_del(s_toast);
        s_toast = NULL;
    }
    if (text == NULL || text[0] == '\0') {
        return;
    }
    s_toast = lv_label_create(lv_scr_act());
    lv_obj_set_style_bg_color(s_toast, cc(HC_INK), 0);
    lv_obj_set_style_bg_opa(s_toast, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(s_toast, cc(HC_PAPER), 0);
    /* Toast 可能包含预设名，走带 NPF 兜底的中文字库避免生僻字缺字。 */
    lv_obj_set_style_text_font(s_toast, harmonia_font_cjk(), 0);
    lv_obj_set_style_pad_left(s_toast, 12, 0);
    lv_obj_set_style_pad_right(s_toast, 12, 0);
    lv_obj_set_style_pad_top(s_toast, 8, 0);
    lv_obj_set_style_pad_bottom(s_toast, 8, 0);
    lv_obj_set_style_radius(s_toast, 0, 0);
    lv_label_set_text(s_toast, text);
    lv_obj_align(s_toast, LV_ALIGN_BOTTOM_MID, 0, -14);
    s_toast_until = lv_tick_get() + 1800u;
}

/* ------------------------------------------------------------------ */
/* 时间 / 输出 / 增益 文案                                             */
/* ------------------------------------------------------------------ */
static const char *filter_short(uint8_t filter)
{
    switch (filter) {
    case CS43131_FILTER_FAST_LL: return "快/低延迟";
    case CS43131_FILTER_FAST_PC: return "快/相位";
    case CS43131_FILTER_SLOW_LL: return "慢/低延迟";
    case CS43131_FILTER_SLOW_PC: return "慢/相位";
    case CS43131_FILTER_NOS:     return "无过采样";
    default:                     return "自定义";
    }
}

static const char *output_long_text(uint8_t profile)
{
    switch (profile) {
    case 0: return "耳机 0.5V";
    case 1: return "耳机 1.0V";
    case 2: return "耳机 1.73V";
    case 3: return "线路输出";
    case 4: return "直通";
    default: return "自动";
    }
}

static void sleep_text(char *buf, size_t size)
{
    if (sleep_timer_is_active()) {
        snprintf(buf, size, "%u 分钟", (unsigned)sleep_timer_get_minutes());
    } else {
        snprintf(buf, size, "关闭");
    }
}

static void clock_hms(const rtc_time_t *t, bool h24, char *buf, size_t size)
{
    unsigned hour = t->hour;
    if (!h24) {
        hour = hour % 12u;
        if (hour == 0u) {
            hour = 12u;
        }
    }
    snprintf(buf, size, "%02u:%02u", hour, (unsigned)t->minute);
}

static bool read_clock(rtc_time_t *out)
{
    if (!rtc_is_ready() || rtc_get_time(out) != ESP_OK) {
        memset(out, 0, sizeof(*out));
        return false;
    }
    return true;
}

static void clock_date_text(const rtc_time_t *t, bool valid, char *buf, size_t size)
{
    static const char *const weekday[] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
    if (!valid) {
        snprintf(buf, size, "----.--.--");
        return;
    }
    const char *wd = (t->weekday < 7u) ? weekday[t->weekday] : "---";
    snprintf(buf, size, "%04u.%02u.%02u  %s", (unsigned)t->year,
             (unsigned)t->month, (unsigned)t->day, wd);
}

/* 控制中心专用：中文年月日与“星期X”，日期放在时间下方，不用短日期版式。 */
static void clock_date_cn_text(const rtc_time_t *t, bool valid, char *buf, size_t size)
{
    static const char *const weekday[] = {"日", "一", "二", "三", "四", "五", "六"};
    if (!valid) {
        snprintf(buf, size, "----年--月--日 星期--");
        return;
    }
    const char *wd = (t->weekday < 7u) ? weekday[t->weekday] : "-";
    snprintf(buf, size, "%04u年%02u月%02u日 星期%s", (unsigned)t->year,
             (unsigned)t->month, (unsigned)t->day, wd);
}

/* 读取电量并生成统一文案（无电池时显示 --%）。 */
static void battery_text(char *buf, size_t size)
{
    battery_info_t info;
    if (battery_read_info(&info) != ESP_OK || !info.available || info.percent == 0xFFu) {
        snprintf(buf, size, "电量 --%%");
    } else if (info.charging || info.vbus_present) {
        snprintf(buf, size, "充电 %u%%", (unsigned)info.percent);
    } else {
        snprintf(buf, size, "电量 %u%%", (unsigned)info.percent);
    }
}

/* 主屏电量盘面与控制中心共用：只输出百分比，不附加状态或“电量”前缀。 */
static void battery_percent_text(char *buf, size_t size)
{
    battery_info_t info;
    if (battery_read_info(&info) == ESP_OK && info.available && info.percent != 0xFFu) {
        snprintf(buf, size, "%u%%", (unsigned)info.percent);
    } else {
        snprintf(buf, size, "--%%");
    }
}

/*
 * 主界面电量：只刷新百分比。充电状态等提示不再占用盘面第二行，
 * 其它界面仍使用 battery_text() 的完整文案。
 */
static void main_refresh_battery_dial(void)
{
    char value[12];
    battery_percent_text(value, sizeof(value));
    label_set_if_changed(s_lbl_side_main, value);
}

static uint8_t volume_percent_now(void)
{
    return audio_volume_level_to_percent(config_store_get_volume());
}

static uint8_t brightness_percent_now(void)
{
    uint32_t raw = config_store_get_brightness();
    return (uint8_t)((raw * 100u + 127u) / 255u);
}

static void time_pair_text(uint32_t sec, bool remaining, char *buf, size_t size)
{
    unsigned m = sec / 60u;
    unsigned s = sec % 60u;
    snprintf(buf, size, "%s%u:%02u", remaining ? "-" : "", m, s);
}

/* ------------------------------------------------------------------ */
/* 主界面画布：局部恢复底图 + 直接像素绘制                              */
/* ------------------------------------------------------------------ */
static void raw_fill(uint16_t color)
{
    for (int i = 0; i < HW * HH; ++i) {
        s_canvas_buf[i] = color;
    }
}

static void raw_rect(int x, int y, int w, int h, uint16_t color)
{
    if (w <= 0 || h <= 0) {
        return;
    }
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > HW ? HW : x + w;
    int y1 = y + h > HH ? HH : y + h;
    for (int yy = y0; yy < y1; ++yy) {
        uint16_t *row = &s_canvas_buf[yy * HW];
        for (int xx = x0; xx < x1; ++xx) {
            row[xx] = color;
        }
    }
}

static void raw_circle(int cx, int cy, int r, uint16_t color)
{
    for (int dy = -r; dy <= r; ++dy) {
        int dx = (int)sqrtf((float)(r * r - dy * dy));
        raw_rect(cx - dx, cy + dy, dx * 2 + 1, 1, color);
    }
}

static void raw_restore(int x, int y, int w, int h)
{
    if (s_static_buf == NULL) {
        return;
    }
    for (int yy = y; yy < y + h; ++yy) {
        if (yy < 0 || yy >= HH) {
            continue;
        }
        int xx = x < 0 ? 0 : x;
        int ww = x + w > HW ? HW - xx : w + (x - xx);
        if (ww > 0) {
            memcpy(&s_canvas_buf[yy * HW + xx], &s_static_buf[yy * HW + xx], (size_t)ww * sizeof(uint16_t));
        }
    }
}

static void canvas_dirty(int x, int y, int w, int h)
{
    if (s_canvas == NULL) {
        return;
    }
    lv_area_t a;
    a.x1 = x;
    a.y1 = y;
    a.x2 = x + w - 1;
    a.y2 = y + h - 1;
    lv_obj_invalidate_area(s_canvas, &a);
}

static void canvas_draw_static(void)
{
    raw_fill(HC565(HC_PAPER));
    const uint16_t ink = HC565(HC_INK);
    /* 顶栏三列：列名贴左上角；竖线随更大的字号留出足够宽的格式/歌曲区域。 */
    raw_rect(0, 90, HW, 1, ink);
    raw_rect(0, PROGRESS_SEP_Y, HW, 1, ink);
    raw_rect(0, PLAY_BAR_Y, HW, 1, ink);
    raw_rect(TOP_FMT_DIVIDER_X, 8, 1, 83, ink);
    raw_rect(TOP_BAT_DIVIDER_X, 8, 1, 83, ink);
    /* 底栏为扩展后的播放控制区（x<344）与右侧音量读数。 */
    raw_rect(PLAY_VOL_DIVIDER_X, PLAY_BAR_Y, 1, HH - PLAY_BAR_Y, ink);
    memcpy(s_static_buf, s_canvas_buf, (size_t)HW * HH * sizeof(uint16_t));
}

/*
 * 26 根黑柱 + 7px 信号橙峰值帽。底边 y=272，最大柱高 162（4+158）；
 * 柱高以 Q4 向下取整到像素，只有像素结果变化才重绘。峰值帽有独立的重力下落
 * 速度，黑柱回落时它先悬停、再加速追赶，但不低于当前柱顶。
 */
static void draw_spectrum(void)
{
    raw_restore(SPEC_AREA_X, SPEC_AREA_Y, SPEC_AREA_W, SPEC_AREA_H);
    const uint16_t ink = HC565(HC_INK);
    const uint16_t orange = HC565(HC_ORANGE);
    s_spec_init = true;
    for (int i = 0; i < SPEC_BARS; ++i) {
        int bar_h = (int)(s_spec_cur_q4[i] >> 4);
        int cap_h = (int)(s_spec_cap_q4[i] >> 4);
        if (bar_h < 0) {
            bar_h = 0;
        } else if (bar_h > SPEC_BAR_MIN_H + SPEC_BAR_H_RANGE) {
            bar_h = SPEC_BAR_MIN_H + SPEC_BAR_H_RANGE;
        }
        if (cap_h < 0) {
            cap_h = 0;
        } else if (cap_h > SPEC_BAR_MIN_H + SPEC_BAR_H_RANGE) {
            cap_h = SPEC_BAR_MIN_H + SPEC_BAR_H_RANGE;
        }
        int bx = SPEC_AREA_X + 2 + (i * 165) / 10;
        int cap_y = SPEC_BASELINE_Y - cap_h - SPEC_CAP_GAP;
        if (cap_y < SPEC_AREA_Y) {
            cap_y = SPEC_AREA_Y;
        }
        raw_rect(bx, SPEC_BASELINE_Y - bar_h, SPEC_BAR_W, bar_h, ink);
        raw_rect(bx, cap_y, SPEC_BAR_W, SPEC_CAP_H, orange);
        s_spec_last_h[i] = bar_h;
        s_spec_last_cap[i] = cap_h;
    }
    canvas_dirty(SPEC_AREA_X, SPEC_AREA_Y, SPEC_AREA_W, SPEC_AREA_H);
}

static void draw_waveform(void)
{
    raw_restore(WAVE_AREA_X, WAVE_AREA_Y, WAVE_AREA_W, WAVE_AREA_H);
    static const uint8_t k_wave_heights[WAVE_SEGS] = {
        8, 14, 22, 18, 26, 12, 16, 24, 20, 10, 15, 25,
        22, 14, 18, 26, 20, 12, 16, 22, 14, 18, 10, 6
    };
    const uint16_t ink = HC565(HC_INK);
    const uint16_t muted = HC565(HC_MUTED);
    const uint16_t orange = HC565(HC_ORANGE);
    const bool playing = s_status.has_song && s_status.playing == MP3_STATE_PLAYING;
    const uint32_t pos_ms = playing ? mp3_player_get_position_ms() : 0u;
    const uint32_t dur_s = s_status.duration_s;
    int active_idx = 0;
    int head_x = 20;
    if (playing && dur_s > 0u) {
        uint64_t pos = pos_ms;
        uint64_t dur = (uint64_t)dur_s * 1000u;
        if (pos > dur) {
            pos = dur;
        }
        active_idx = (int)((pos * WAVE_SEGS) / dur);
        if (active_idx >= WAVE_SEGS) {
            active_idx = WAVE_SEGS - 1;
        }
        head_x = 20 + (int)((pos * 414u) / dur);
    }
    for (int i = 0; i < WAVE_SEGS; ++i) {
        float level = 0.0f;
        if (playing) {
            int center = (int)(((uint32_t)i * 512u + 256u) / WAVE_SEGS);
            float peak = 0.0f;
            for (int k = -9; k <= 9; ++k) {
                int idx = center + k;
                if (idx < 0) {
                    idx = 0;
                } else if (idx >= 512) {
                    idx = 511;
                }
                float v = fabsf(s_pcm_snapshot[idx]);
                if (v > peak) {
                    peak = v;
                }
            }
            level = peak * 3.2f;
            if (level > 1.0f) {
                level = 1.0f;
            }
        }
        /* 静音时仍保留 35% 的细线包络，呼应参考主题的可见波形轨。 */
        int wh = (int)((float)k_wave_heights[i] * (0.35f + 0.65f * level));
        if (wh < 4) {
            wh = 4;
        }
        uint16_t col = (playing && i <= active_idx) ? ink : muted;
        int wx = 20 + i * 18;
        raw_rect(wx, WAVE_AXIS_Y - wh / 2, 3, wh, col);
    }
    if (playing && dur_s > 0u) {
        raw_circle(head_x, WAVE_AXIS_Y, 5, orange);
    }
    canvas_dirty(WAVE_AREA_X, WAVE_AREA_Y, WAVE_AREA_W, WAVE_AREA_H);
}

/* ------------------------------------------------------------------ */
/* 主界面构造                                                          */
/* ------------------------------------------------------------------ */
static void wave_seek_cb(lv_event_t *e)
{
    (void)e;
    if (s_page != PAGE_MAIN) {
        return;
    }
    lv_indev_t *indev = lv_indev_get_act();
    if (indev == NULL) {
        return;
    }
    lv_point_t pt;
    lv_indev_get_point(indev, &pt);
    if (s_status.duration_s == 0u || !s_status.has_song) {
        return;
    }
    int rel = pt.x - 20;
    if (rel < 0) {
        rel = 0;
    } else if (rel > 414) {
        rel = 414;
    }
    uint32_t target = (uint32_t)(((uint64_t)rel * s_status.duration_s) / 414u);
    if (target >= s_status.duration_s) {
        target = s_status.duration_s - 1u;
    }
    player_controller_seek(target);
    s_status_force = true;
    s_wave_force = true;
}

static void play_toggle_cb(lv_event_t *e)
{
    (void)e;
    player_controller_toggle();
    s_status_force = true;
    s_wave_force = true;
}

static void prev_cb(lv_event_t *e)
{
    (void)e;
    player_controller_prev();
    s_status_force = true;
    s_wave_force = true;
}

static void next_cb(lv_event_t *e)
{
    (void)e;
    player_controller_next();
    s_status_force = true;
    s_wave_force = true;
}

static void gesture_cb(lv_event_t *e);

static void build_main_screen(lv_obj_t *scr)
{
    s_main = lv_obj_create(scr);
    lv_obj_remove_style_all(s_main);
    lv_obj_set_pos(s_main, 0, 0);
    lv_obj_set_size(s_main, HW, HH);
    lv_obj_set_style_bg_color(s_main, cc(HC_PAPER), 0);
    lv_obj_set_style_bg_opa(s_main, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_main, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_main, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_main, gesture_cb, LV_EVENT_ALL, NULL);

    s_canvas = lv_canvas_create(s_main);
    lv_canvas_set_buffer(s_canvas, s_canvas_buf, HW, HH, LV_COLOR_FORMAT_RGB565);
    lv_obj_set_pos(s_canvas, 0, 0);
    lv_obj_remove_flag(s_canvas, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_canvas, LV_OBJ_FLAG_SCROLLABLE);
    canvas_draw_static();

    const lv_font_t *f_body = harmonia_font_cjk();
    const lv_font_t *f_mono = &font_grid_mono_14;
    const lv_font_t *f_num = harmonia_font_num();
    /* 中文字体只覆盖常用字，f_body 在运行期挂了系统 NPF 兜底以容纳任意歌名。 */
    const lv_font_t *f_icon12 = &lv_font_montserrat_12;
    const lv_font_t *f_icon32 = &lv_font_montserrat_32;
    const lv_font_t *f_icon38 = &lv_font_montserrat_38;

    /*
     * 02 三栏歌曲信息：格式 / 歌曲（标题 + TRACK）/ 电量。
     * 三栏的小标题统一贴各自区域左上角；格式与歌曲主信息放大 1.5 倍。
     * 格式详情与 TRACK 放在 y=67 的同一底线上，字号/字体保持一致。
     * 电量只保留百分比，不再显示“已充满/放电中”等状态提示。
     */
    label_make(s_main, TOP_FMT_X, 8, 80, "格式", f_body, HC_MUTED, false, LV_TEXT_ALIGN_LEFT);
    label_make(s_main, TOP_SONG_X, 8, 140, "标题", f_body, HC_MUTED, false, LV_TEXT_ALIGN_LEFT);
    label_make(s_main, TOP_BAT_X, 8, 68, "电量", f_body, HC_MUTED, false, LV_TEXT_ALIGN_LEFT);

    s_lbl_fmt_main = label_make(s_main, TOP_FMT_X, TOP_INFO_MAIN_Y, TOP_FMT_W, "---",
                                f_body, HC_INK, false, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_transform_zoom(s_lbl_fmt_main, TOP_INFO_ZOOM, 0);
    lv_obj_set_style_transform_pivot_x(s_lbl_fmt_main, 0, 0);
    lv_obj_set_style_transform_pivot_y(s_lbl_fmt_main, 0, 0);
    s_lbl_fmt_sub = label_make(s_main, TOP_FMT_X, TOP_INFO_DETAIL_Y, TOP_FMT_W, "--bit/--kHz",
                               f_mono, HC_INK, false, LV_TEXT_ALIGN_LEFT);
    s_lbl_title = label_make(s_main, TOP_SONG_X, TOP_INFO_MAIN_Y, TOP_SONG_TEXT_W, "暂无曲目",
                             f_body, HC_INK, false, LV_TEXT_ALIGN_LEFT);
    lv_label_set_long_mode(s_lbl_title, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_anim_duration(s_lbl_title, 5200, 0);
    lv_obj_set_style_transform_zoom(s_lbl_title, TOP_INFO_ZOOM, 0);
    lv_obj_set_style_transform_pivot_x(s_lbl_title, 0, 0);
    lv_obj_set_style_transform_pivot_y(s_lbl_title, 0, 0);
    s_lbl_track = label_make(s_main, TOP_SONG_X, TOP_INFO_DETAIL_Y, TOP_SONG_W, "TRACK -- / --",
                             f_mono, HC_NEAR_INK, false, LV_TEXT_ALIGN_LEFT);
    s_lbl_side_main = label_make(s_main, TOP_BAT_X, TOP_INFO_MAIN_Y, 68, "--%",
                                 &lv_font_montserrat_24, HC_INK, false, LV_TEXT_ALIGN_LEFT);

    /* 03 频谱区不再显示右下角的频段范围文字，仅保留动态柱状图。 */

    /* 04 进度分隔线、波形与时间整组上移 12px；时间在控制栏上方留 16px。 */
    s_lbl_time_cur = label_make(s_main, 18, 328, 100, "0:00", f_mono, HC_INK, false, LV_TEXT_ALIGN_LEFT);
    s_lbl_time_rem = label_make(s_main, 336, 328, 100, "-0:00", f_mono, HC_INK, false, LV_TEXT_ALIGN_RIGHT);
    lv_obj_set_style_transform_zoom(s_lbl_time_cur, TIME_FONT_ZOOM, 0);
    lv_obj_set_style_transform_pivot_x(s_lbl_time_cur, 0, 0);
    lv_obj_set_style_transform_pivot_y(s_lbl_time_cur, 8, 0);
    lv_obj_set_style_transform_zoom(s_lbl_time_rem, TIME_FONT_ZOOM, 0);
    lv_obj_set_style_transform_pivot_x(s_lbl_time_rem, 100, 0);
    lv_obj_set_style_transform_pivot_y(s_lbl_time_rem, 8, 0);

    /*
     * 05 播放控制行的三个图标以同一中轴居中；两侧 70px、中央 84px 的
     * 实线方块既是可见的点击区域，也是实际 LVGL 对象，不再是透明热区。
     */
    lv_obj_t *prev_btn = solid_square_button(
        s_main, 17, PLAY_BTN_CENTER_Y - PLAY_BTN_SIDE / 2, PLAY_BTN_SIDE, prev_cb);
    lv_obj_t *prev_icon = label_make(prev_btn, 0, 0, 0, LV_SYMBOL_PREV, f_icon32,
                                     HC_INK, false, LV_TEXT_ALIGN_CENTER);
    lv_obj_center(prev_icon);

    lv_obj_t *play_btn = solid_square_button(
        s_main, 130, PLAY_BTN_CENTER_Y - PLAY_BTN_CENTER_SIDE / 2, PLAY_BTN_CENTER_SIDE, play_toggle_cb);
    s_lbl_play_icon = label_make(play_btn, 0, 0, 0, LV_SYMBOL_PLAY, f_icon38,
                                 HC_INK, false, LV_TEXT_ALIGN_CENTER);
    lv_obj_center(s_lbl_play_icon);

    lv_obj_t *next_btn = solid_square_button(
        s_main, 257, PLAY_BTN_CENTER_Y - PLAY_BTN_SIDE / 2, PLAY_BTN_SIDE, next_cb);
    lv_obj_t *next_icon = label_make(next_btn, 0, 0, 0, LV_SYMBOL_NEXT, f_icon32,
                                     HC_INK, false, LV_TEXT_ALIGN_CENTER);
    lv_obj_center(next_icon);

    label_make(s_main, 393, 430, 57, "音量", f_body, HC_MUTED, false, LV_TEXT_ALIGN_RIGHT);

    /* 音量数字贴音量区左侧，与下一首按钮共用水平中轴，清掉百分号。 */
    s_lbl_vol_big = label_make(s_main, 352, PLAY_BTN_CENTER_Y - f_num->line_height / 2, 98, "00",
                               f_num, HC_INK, false, LV_TEXT_ALIGN_LEFT);

    /* 波形触摸寻址热区：事件冒泡到根对象，保证从左侧边缘起手仍可拉出曲库。 */
    lv_obj_t *wave_hit = hit_area(s_main, WAVE_AREA_X, WAVE_AXIS_Y - 16, 436, 36, NULL, NULL);
    lv_obj_add_flag(wave_hit, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_event_cb(wave_hit, wave_seek_cb, LV_EVENT_RELEASED, NULL);

    /* 不可见的左/下/上边缘提示线，仅作低对比度可发现性提示，不抢视觉。 */
    label_make(s_main, 2, 196, 12, LV_SYMBOL_LEFT, f_icon12, HC_MUTED, false, LV_TEXT_ALIGN_LEFT);
    label_make(s_main, 199, 448, 60, LV_SYMBOL_UP, f_icon12, HC_MUTED, false, LV_TEXT_ALIGN_CENTER);
    /* 底栏三个热区与主屏所有子对象都冒泡到 s_main 的根手势回调。 */
    events_bubble_recursive(s_main);
}

/* ------------------------------------------------------------------ */
/* 主界面实时刷新                                                      */
/* ------------------------------------------------------------------ */
static void main_refresh_texts(const rtc_time_t *rt, bool rtc_ok)
{
    (void)rt;
    (void)rtc_ok;
    char buf[160];
    const player_controller_status_t *st = &s_status;
    const char *title = (st->has_song && st->title[0]) ? st->title :
                        ((st->has_song && st->song_name[0]) ? st->song_name : "暂无曲目");
    char title_buf[160];
    char *shown_title = title_buf;
    if (st->has_song && strcmp(title, "暂无曲目") != 0) {
        playlist_song_display_name(title, title_buf, sizeof(title_buf));
    } else {
        snprintf(title_buf, sizeof(title_buf), "%s", title);
    }
    label_set_if_changed(s_lbl_title, shown_title);
    if (st->has_song && st->dir_song_count > 0u) {
        snprintf(buf, sizeof(buf), "TRACK %02u / %02u",
                 (unsigned)(st->cur_song_in_dir + 1u), (unsigned)st->dir_song_count);
    } else {
        snprintf(buf, sizeof(buf), "TRACK -- / --");
    }
    label_set_if_changed(s_lbl_track, buf);

    const char *path = player_controller_get_current_path();
    const char *dot = (path != NULL) ? strrchr(path, '.') : NULL;
    if (dot != NULL && dot[1] != '\0') {
        size_t n = 0;
        for (const char *p = dot + 1; *p != '\0' && n + 1u < sizeof(buf); ++p) {
            char ch = *p;
            if (ch >= 'a' && ch <= 'z') {
                ch = (char)(ch - 'a' + 'A');
            }
            buf[n++] = ch;
        }
        buf[n] = '\0';
        label_set_if_changed(s_lbl_fmt_main, buf);
    } else {
        label_set_if_changed(s_lbl_fmt_main, "---");
    }
    uint32_t sr = st->has_song ? mp3_player_get_sample_rate() : 0u;
    uint32_t bits = st->has_song ? mp3_player_get_bits_per_sample() : 0u;
    if (sr > 0u && bits > 0u) {
        uint32_t rem = sr % 1000u;
        if (rem == 0u) {
            snprintf(buf, sizeof(buf), "%ubit/%ukHz", (unsigned)bits, (unsigned)(sr / 1000u));
        } else {
            /* 保留真实采样率的十进制位，去掉末尾的零：44.1、22.05、11.025kHz。 */
            char frac[4];
            snprintf(frac, sizeof(frac), "%03u", (unsigned)rem);
            for (int i = 2; i > 0 && frac[i] == '0'; --i) {
                frac[i] = '\0';
            }
            snprintf(buf, sizeof(buf), "%ubit/%u.%skHz", (unsigned)bits,
                     (unsigned)(sr / 1000u), frac);
        }
        label_set_if_changed(s_lbl_fmt_sub, buf);
    } else {
        label_set_if_changed(s_lbl_fmt_sub, "--bit/--kHz");
    }

    char vbuf[8];
    snprintf(vbuf, sizeof(vbuf), "%02u", (unsigned)volume_percent_now());
    label_set_if_changed(s_lbl_vol_big, vbuf);
    label_set_if_changed(s_lbl_play_icon, st->playing == MP3_STATE_PLAYING ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);

    uint32_t pos_s = st->has_song ? (mp3_player_get_position_ms() / 1000u) : 0u;
    if (st->duration_s > 0u && pos_s > st->duration_s) {
        pos_s = st->duration_s;
    }
    char tbuf[16];
    time_pair_text(pos_s, false, tbuf, sizeof(tbuf));
    label_set_if_changed(s_lbl_time_cur, tbuf);
    uint32_t rem = (st->duration_s > pos_s) ? (st->duration_s - pos_s) : 0u;
    time_pair_text(rem, true, tbuf, sizeof(tbuf));
    label_set_if_changed(s_lbl_time_rem, tbuf);
}

static void main_update_dynamic(bool force)
{
    if (s_main == NULL || s_page != PAGE_MAIN) {
        return;
    }
    uint32_t now = lv_tick_get();
    if (force || s_status_force || (now - s_last_status_ms) >= 100u) {
        player_controller_get_status(&s_status);
        s_last_status_ms = now;
        s_status_force = false;
        main_refresh_texts(NULL, false);
    }
    /* 电量计读取走 PMU I2C；主界面仅每 2 秒采样一次，不跟随视觉刷新。 */
    if (force || s_last_battery_ms == 0u || (now - s_last_battery_ms) >= 2000u) {
        s_last_battery_ms = now;
        main_refresh_battery_dial();
    }

    const bool playing = s_status.has_song && s_status.playing == MP3_STATE_PLAYING;
    bool skip_spec = false;
    if (playing) {
        uint32_t epoch = 0;
        if (harmonia_spectrum_copy(s_pcm_snapshot, &epoch)) {
            if (epoch != s_spec_epoch) {
                s_spec_epoch = epoch;
                harmonia_spectrum_analyze(s_pcm_snapshot,
                                          mp3_player_get_sample_rate(), s_spec_target);
            } else {
                memset(s_spec_target, 0, sizeof(s_spec_target));
            }
        } else {
            skip_spec = true; /* 恰逢快照发布，本拍沿用上一帧柱高再重试。 */
        }
    } else {
        memset(s_spec_target, 0, sizeof(s_spec_target));
        s_spec_epoch = 0u;
    }

    /*
     * 中央频谱随 33ms 主定时器逐帧刷新：FFT 目标来自音频任务的无锁快照，
     * 柱体与峰值帽只做整数 Q4 平滑和重力运算，不占音频任务时间。
     * 只有像素高度真的变化才恢复底图并重绘，静音稳定后自动停止刷屏。
     */
    if (!skip_spec) {
        bool changed = !s_spec_init;
        for (int i = 0; i < SPEC_BARS; ++i) {
            uint8_t raw = s_spec_target[i];
            if (raw > 100u) {
                raw = 100u;
            }
            /* 目标像素高 4..162，整体左移 4 位成为 Q4 定点值。 */
            int16_t target_q4 = (int16_t)((((int)raw * SPEC_BAR_H_RANGE) / 100 +
                                            SPEC_BAR_MIN_H) << 4);
            int cur = s_spec_cur_q4[i];
            int diff = (int)target_q4 - cur;
            if (diff > 0) {
                int step = (diff * SPEC_ATTACK_NUM) >> 4;
                /* 纯右移在差值为 1 时等于 0，会让柱顶永久差 1 像素；至少走 1 个 Q4。 */
                if (step == 0) {
                    step = 1;
                }
                cur += step;
            } else if (diff < 0) {
                cur += (diff * SPEC_RELEASE_NUM) >> 4;
                if (cur < (int)target_q4) {
                    cur = target_q4;
                }
            }
            s_spec_cur_q4[i] = (int16_t)cur;

            int cap = s_spec_cap_q4[i];
            int vel = s_spec_cap_vel_q4[i];
            if (cur >= cap) {
                /* 柱顶把帽顶起来：跟住柱顶并清零速度，形成短暂悬停。 */
                cap = cur;
                vel = 0;
            } else {
                /* 自由落体：每帧累加 3 个 Q4 速度单位，直到被当前柱顶接住。 */
                vel += SPEC_GRAVITY_Q4;
                cap -= vel;
                if (cap < cur) {
                    cap = cur;
                }
            }
            s_spec_cap_q4[i] = (int16_t)cap;
            s_spec_cap_vel_q4[i] = (int16_t)vel;

            int bar_h = cur >> 4;
            int cap_h = cap >> 4;
            if (bar_h != s_spec_last_h[i] || cap_h != s_spec_last_cap[i]) {
                changed = true;
            }
        }
        if (changed) {
            draw_spectrum();
        }
    }

    /*
     * 底部波形与播放头仍按 220ms 步进；触摸、切歌、播放切换或返回主界面
     * 置 s_wave_force 时立即绘制，不等待倒计时。
     */
    if (!force && !s_wave_force &&
        (uint32_t)(now - s_last_wave_ms) < WAVE_STEP_MS) {
        return;
    }
    s_last_wave_ms = now;
    if (playing || s_was_playing || force || s_wave_force) {
        draw_waveform();
    }
    s_wave_force = false;
    s_was_playing = playing;
}

/* ------------------------------------------------------------------ */
/* 公共设置动作                                                        */
/* ------------------------------------------------------------------ */
static void toggle_bluetooth(void)
{
    bool on = !bt_service_is_enabled();
    bt_service_set_enabled(on);
    toast_show(on ? "蓝牙已开启" : "蓝牙已关闭");
}

static void cycle_output_profile(void)
{
    uint8_t p = config_store_get_output_profile();
    p = (uint8_t)((p + 1u) % 5u);
    audio_set_output_profile(p);
    config_store_set_output_profile(p);
    char msg[48];
    snprintf(msg, sizeof(msg), "输出 / %s", output_long_text(p));
    toast_show(msg);
    s_status_force = true;
}

static void cycle_sleep_timer(void)
{
    static const uint8_t options[] = {0, 15, 30, 60};
    uint32_t cur = sleep_timer_is_active() ? sleep_timer_get_minutes() : 0u;
    int next = 0;
    for (int i = 0; i < 4; ++i) {
        if ((uint32_t)options[i] == cur) {
            next = (i + 1) % 4;
            break;
        }
    }
    uint32_t mins = options[next];
    sleep_timer_set(mins);
    char msg[48];
    if (mins == 0u) {
        snprintf(msg, sizeof(msg), "睡眠定时: 关闭");
    } else {
        snprintf(msg, sizeof(msg), "睡眠定时: %u 分钟", (unsigned)mins);
    }
    toast_show(msg);
}

static bool toggle_time_format(void)
{
    bool h24 = !config_store_get_time_24h();
    config_store_set_time_24h(h24);
    toast_show(h24 ? "时间格式: 24 小时" : "时间格式: 12 小时");
    s_std_last_sec = UINT32_MAX;
    s_cc_last_clock_s = UINT32_MAX;
    return h24;
}

static bool toggle_lyrics(void)
{
    bool on = !config_store_get_lyrics();
    config_store_set_lyrics(on);
    toast_show(on ? "歌词已开启" : "歌词已关闭");
    return on;
}

static bool toggle_battery_care(void)
{
    bool on = !config_store_get_batt_care();
    battery_set_health_protection(on);
    config_store_set_batt_care(on);
    toast_show(on ? "电池保护已开启" : "电池保护已关闭");
    s_last_battery_ms = 0;
    return on;
}

static void cycle_dac_filter(void)
{
    static const uint8_t options[] = {
        CS43131_FILTER_FAST_LL, CS43131_FILTER_FAST_PC,
        CS43131_FILTER_SLOW_LL, CS43131_FILTER_SLOW_PC, CS43131_FILTER_NOS
    };
    uint8_t cur = config_store_get_dac_filter();
    int next = 0;
    for (int i = 0; i < 5; ++i) {
        if (options[i] == cur) {
            next = (i + 1) % 5;
            break;
        }
    }
    uint8_t nf = options[next];
    cs43131_set_pcm_filter((cs43131_filter_t)nf);
    config_store_set_dac_filter(nf);
    char msg[48];
        snprintf(msg, sizeof(msg), "数字滤波 / %s", filter_short(nf));
    toast_show(msg);
    s_status_force = true;
}

static void volume_unlock_apply(void)
{
    sleep_timer_fade_cancel();
    bool unlock = !config_store_get_volume_unlock();
    if (unlock) {
        audio_set_volume_level(0);
        bt_service_note_volume(0);
        config_store_set_volume_unlock(true, 0);
    toast_show("音量上限已解除 / 输出已静音");
    } else {
        uint8_t cur = config_store_get_volume();
        config_store_set_volume_unlock(false, cur);
        if (!audio_bt_profile_active()) {
            audio_set_volume_level(cur);
        }
    toast_show("安全音量上限已恢复");
    }
    s_status_force = true;
}

/* ------------------------------------------------------------------ */
/* 控制中心                                                            */
/* ------------------------------------------------------------------ */
static void cc_refresh_bars(void)
{
    if (s_page != PAGE_CONTROL || s_cc_bar_lbl[0] == NULL) {
        return;
    }
    uint8_t vol = volume_percent_now();
    uint8_t bright = brightness_percent_now();
    char buf[40];
    snprintf(buf, sizeof(buf), "音量 / %u%%", (unsigned)vol);
    label_set_if_changed(s_cc_bar_lbl[0], buf);
    snprintf(buf, sizeof(buf), "亮度 / %u%%", (unsigned)bright);
    label_set_if_changed(s_cc_bar_lbl[1], buf);
    int vol_lit = (vol * 20 + 99) / 100;
    int bri_lit = (bright * 20 + 99) / 100;
    for (int i = 0; i < 20; ++i) {
        lv_obj_set_style_bg_color(s_cc_seg[0][i], cc(i < vol_lit ? HC_INK : HC_SECONDARY), 0);
        lv_obj_set_style_bg_color(s_cc_seg[1][i], cc(i < bri_lit ? HC_ORANGE : HC_SECONDARY), 0);
    }
}

static void cc_refresh_values(void)
{
    if (s_page != PAGE_CONTROL || s_cc_val[0] == NULL) {
        return;
    }
    bool bt = bt_service_is_enabled();
    label_set_if_changed(s_cc_param_val[0], bt ? "已开启" : "已关闭");
    label_set_if_changed(s_cc_param_val[1], output_long_text(config_store_get_output_profile()));
    char eqname[40] = {0};
    if (!config_store_get_eq(eqname, sizeof(eqname), NULL) || eqname[0] == '\0') {
        snprintf(eqname, sizeof(eqname), "原声");
    } else {
        char *dot = strrchr(eqname, '.');
        if (dot != NULL) {
            *dot = '\0';
        }
    }
    label_set_if_changed(s_cc_param_val[2], eqname);
    char buf[64];
    sleep_text(buf, sizeof(buf));
    label_set_if_changed(s_cc_val[1], buf);
    label_set_if_changed(s_cc_val[2], output_long_text(config_store_get_output_profile()));
    label_set_if_changed(s_cc_val[3], config_store_get_time_24h() ? "24 小时制" : "12 小时制");
    cc_refresh_bars();
}

static void cc_refresh_clock(bool force)
{
    if (s_page != PAGE_CONTROL || s_cc_time == NULL) {
        return;
    }
    uint32_t sec = lv_tick_get() / 1000u;
    if (!force && sec == s_cc_last_clock_s) {
        return;
    }
    s_cc_last_clock_s = sec;
    rtc_time_t t;
    bool ok = read_clock(&t);
    bool h24 = config_store_get_time_24h();
    char buf[32];
    if (ok) {
        clock_hms(&t, h24, buf, sizeof(buf));
        if (!h24) {
            strncat(buf, t.hour < 12u ? " 上午" : " 下午", sizeof(buf) - strlen(buf) - 1u);
        }
    } else {
        snprintf(buf, sizeof(buf), "--:--");
    }
    label_set_if_changed(s_cc_time, buf);
    clock_date_cn_text(&t, ok, buf, sizeof(buf));
    label_set_if_changed(s_cc_date, buf);
    battery_percent_text(buf, sizeof(buf));
    label_set_if_changed(s_cc_bat, buf);
}

static void cc_refresh_all(bool force_clock)
{
    cc_refresh_values();
    cc_refresh_clock(force_clock);
}

static void cc_slider_apply(int which, int x)
{
    int pct = ((x - 18) * 100) / 414;
    if (pct < 0) {
        pct = 0;
    } else if (pct > 100) {
        pct = 100;
    }
    if (which == 0) {
        uint8_t level = (uint8_t)((pct * 30 + 50) / 100);
        if (level > 30u) {
            level = 30u;
        }
        audio_set_volume_level(level);
        config_store_set_volume_deferred(level);
    } else {
        uint32_t raw = ((uint32_t)pct * 255u + 50u) / 100u;
        if (raw < CONFIG_STORE_BRIGHTNESS_MIN) {
            raw = CONFIG_STORE_BRIGHTNESS_MIN;
        } else if (raw > 255u) {
            raw = 255u;
        }
        display_set_brightness((uint8_t)raw);
        config_store_set_brightness_deferred((uint8_t)raw);
    }
    cc_refresh_bars();
    s_status_force = true;
    s_cc_slider_dirty = true;
}

static void cc_slider_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING &&
        code != LV_EVENT_RELEASED && code != LV_EVENT_PRESS_LOST) {
        return;
    }
    int which = (int)(intptr_t)lv_event_get_user_data(e);
    if (code == LV_EVENT_PRESSED) {
        if (s_page != PAGE_CONTROL || s_sheet_animating || s_sheet_dragging) {
            return;
        }
        lv_indev_t *indev = lv_indev_get_act();
        if (indev == NULL) {
            return;
        }
        lv_indev_get_point(indev, &s_cc_slider_start);
        s_cc_slider_active = which;
        s_cc_slider_horizontal = false;
        s_cc_slider_dirty = false;
        return;
    }
    if (s_cc_slider_active != which) {
        return;
    }
    lv_indev_t *indev = lv_indev_get_act();
    if (indev == NULL) {
        return;
    }
    lv_point_t pt;
    lv_indev_get_point(indev, &pt);
    if (code == LV_EVENT_PRESSING) {
        if (s_page != PAGE_CONTROL || s_sheet_animating || s_sheet_dragging) {
            return;
        }
        if (!s_cc_slider_horizontal) {
            int adx = abs(pt.x - s_cc_slider_start.x);
            int ady = abs(pt.y - s_cc_slider_start.y);
            /* 先判方向：横向才属于滑条，竖向冒泡给根对象接管为抽屉收回。 */
            if (adx >= SHEET_EDGE_SLOP && adx > ady) {
                s_cc_slider_horizontal = true;
            } else {
                return;
            }
        }
        cc_slider_apply(which, pt.x);
        return;
    }
    bool had_horizontal = s_cc_slider_horizontal;
    bool dirty = s_cc_slider_dirty;
    /* 没有形成横向拖拽、也没有被抽屉接管的轻触，在抬手时按原位置设值。 */
    if (code == LV_EVENT_RELEASED && !had_horizontal && !s_sheet_animating &&
        !s_sheet_dragging && s_page == PAGE_CONTROL) {
        cc_slider_apply(which, pt.x);
        dirty = true;
    }
    if (dirty) {
        config_store_flush_pending(true);
        bt_store_flush_pending(true);
    }
    s_cc_slider_active = -1;
    s_cc_slider_horizontal = false;
    s_cc_slider_dirty = false;
}

static void cc_param_cb(lv_event_t *e)
{
    int which = (int)(intptr_t)lv_event_get_user_data(e);
    if (which == 0) {
        toggle_bluetooth();
    } else if (which == 1) {
        cycle_output_profile();
    } else {
        char name[48] = {0};
        if (!config_store_get_eq(name, sizeof(name), NULL) || name[0] == '\0') {
            toast_show("均衡器 / 原声");
        } else {
            char msg[80];
            snprintf(msg, sizeof(msg), "均衡器 / %s", name);
            toast_show(msg);
        }
    }
    cc_refresh_all(false);
}

static void cc_tile_cb(lv_event_t *e)
{
    int which = (int)(intptr_t)lv_event_get_user_data(e);
    if (which == 0) {
        settings_open();
    } else if (which == 1) {
        cycle_sleep_timer();
        cc_refresh_values();
    } else if (which == 2) {
        cycle_output_profile();
        cc_refresh_values();
    } else {
        standby_open();
    }
}

static void cc_slider_events(lv_obj_t *track, int which)
{
    lv_obj_add_event_cb(track, cc_slider_cb, LV_EVENT_ALL, (void *)(intptr_t)which);
}

static void control_open(void)
{
    overlay_destroy_only();
    s_page = PAGE_CONTROL;
    make_overlay();
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_overlay, gesture_cb, LV_EVENT_ALL, NULL);

    const lv_font_t *f_body = harmonia_font_cjk();
    const lv_font_t *f_mono = &font_grid_mono_14;
    const lv_font_t *f_num = harmonia_font_num();

    /*
     * 顶区只留时间、中文完整日期与右上角电量百分比：删除“控制中心 / 01”、
     * 独立电量文案、“和声 / 本地”副标题；右侧电量字号略小于主时间。
     * 顶部高度由 112px 收紧到 92px，下面所有分区与命中区随之上移 20px。
     */
    s_cc_time = label_make(s_overlay, 18, 10, 260, "00:00", f_num, HC_INK, false, LV_TEXT_ALIGN_LEFT);
    s_cc_date = label_make(s_overlay, 18, 50, 324, "----年--月--日 星期--", f_body, HC_INK, false, LV_TEXT_ALIGN_LEFT);
    s_cc_bat = label_make(s_overlay, 322, 8, 128, "--%", &lv_font_montserrat_38,
                          HC_INK, false, LV_TEXT_ALIGN_RIGHT);
    hline(s_overlay, 0, 92, HW);

    /* 3 个参数格：连接 / 输出 / 均衡（下移后的统一基准均比上一版少 20px）。 */
    static const char *const k_param_head[3] = {"01 连接", "02 输出", "03 均衡"};
    static const char *const k_param_sub[3] = {"蓝牙", "CS43131", "预设"};
    const int px[3] = {0, 153, 306};
    const int pw[3] = {153, 153, 154};
    vline(s_overlay, 153, 92, 85);
    vline(s_overlay, 306, 92, 85);
    hline(s_overlay, 0, 176, HW);
    for (int i = 0; i < 3; ++i) {
        label_make(s_overlay, px[i] + 10, 99, pw[i] - 18, k_param_head[i], f_body, HC_ORANGE, false, LV_TEXT_ALIGN_LEFT);
        s_cc_param_val[i] = label_make(s_overlay, px[i] + 10, 121, pw[i] - 18, "---", f_body, HC_INK, true, LV_TEXT_ALIGN_LEFT);
        label_make(s_overlay, px[i] + 10, 151, pw[i] - 18, k_param_sub[i], f_body, HC_MUTED, false, LV_TEXT_ALIGN_LEFT);
        hit_area(s_overlay, px[i], 92, pw[i], 84, cc_param_cb, (void *)(intptr_t)i);
    }

    /* 音量 / 亮度：各 20 段，宽 15、步进 21，x=18..447。 */
    s_cc_bar_lbl[0] = label_make(s_overlay, 18, 184, 260, "音量 / 50%", f_body, HC_INK, false, LV_TEXT_ALIGN_LEFT);
    s_cc_bar_lbl[1] = label_make(s_overlay, 18, 246, 260, "亮度 / 50%", f_body, HC_INK, false, LV_TEXT_ALIGN_LEFT);
    for (int row = 0; row < 2; ++row) {
        int y = row == 0 ? 206 : 268;
        for (int i = 0; i < 20; ++i) {
            s_cc_seg[row][i] = deco_rect(s_overlay, 18 + i * 21, y, 15, 22, HC_SECONDARY, false);
        }
        lv_obj_t *track = hit_area(s_overlay, 0, y - 12, HW, 46, NULL, NULL);
        cc_slider_events(track, row);
    }
    hline(s_overlay, 0, 308, HW);

    /* 底部 4 个入口。 */
    static const char *const k_tile_no[4] = {"01", "02", "03", "04"};
    static const char *const k_tile_name[4] = {"设置", "睡眠", "输出", "时钟"};
    for (int i = 0; i < 4; ++i) {
        int x = i * 115;
        if (i > 0) {
            vline(s_overlay, x, 308, 132);
        }
        label_make(s_overlay, x + 10, 318, 95, k_tile_no[i], f_mono, HC_ORANGE, false, LV_TEXT_ALIGN_LEFT);
        label_make(s_overlay, x + 10, 338, 98, k_tile_name[i], f_body, HC_INK, false, LV_TEXT_ALIGN_LEFT);
        s_cc_val[i] = label_make(s_overlay, x + 10, 372, 104, i == 0 ? "进入" : "---", f_body, HC_MUTED, true, LV_TEXT_ALIGN_LEFT);
        hit_area(s_overlay, x, 308, 115, 132, cc_tile_cb, (void *)(intptr_t)i);
        label_make(s_overlay, x + 10, 410, 95, i == 0 ? "打开面板" : (i == 1 ? "轻触切换" : (i == 2 ? "轻触切换" : "待机表盘")), f_body, HC_MUTED, false, LV_TEXT_ALIGN_LEFT);
    }
    events_bubble_recursive(s_overlay);
    cc_refresh_all(true);
}

/* ------------------------------------------------------------------ */
/* 曲库抽屉（虚拟列表）                                                */
/* ------------------------------------------------------------------ */
static bool lib_view_bounds(uint32_t *start, uint32_t *count)
{
    uint32_t songs = playlist_song_count();
    uint32_t dirs = playlist_dir_count();
    *start = 0;
    *count = 0;
    if (s_lib_tab_idx == 0) {
        *count = dirs;
        return *count > 0;
    }
    *count = songs;
    return *count > 0;
}

/* 自定义滚动条不用 LVGL 自带样式：槽固定，滑块/帽随列表滚动同步。 */
static void lib_scroll_update_visuals(int32_t sy)
{
    if (s_lib_scroll_track == NULL || s_lib_scroll_thumb == NULL) {
        return;
    }
    if (s_lib_scroll_max <= 0 || s_lib_thumb_h <= 0) {
        lv_obj_add_flag(s_lib_scroll_track, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_lib_scroll_thumb, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_remove_flag(s_lib_scroll_track, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(s_lib_scroll_thumb, LV_OBJ_FLAG_HIDDEN);
    if (sy < 0) {
        sy = 0;
    }
    if (sy > s_lib_scroll_max) {
        sy = s_lib_scroll_max;
    }
    int32_t travel = LIB_SCROLL_TRACK_H - s_lib_thumb_h;
    if (travel < 0) {
        travel = 0;
    }
    int32_t top = LIB_SCROLL_TRACK_Y + (int32_t)(((int64_t)sy * travel) / s_lib_scroll_max);
    s_lib_thumb_y = top;
    lv_obj_set_y(s_lib_scroll_thumb, top);
}

static void lib_alpha_style(void)
{
    int active = -1;
    if (s_lib_alpha_touching) {
        active = (int)s_lib_alpha_active;
    } else if (s_lib_alpha_count > 0u) {
        for (int i = 0; i < (int)s_lib_alpha_count; ++i) {
            if (s_lib_alpha_first[i] <= s_lib_first) {
                active = i;
            } else {
                break;
            }
        }
        s_lib_alpha_active = (int8_t)active;
    }
    for (int i = 0; i < LIB_ALPHA_MAX; ++i) {
        lv_obj_t *lbl = s_lib_alpha_lbl[i];
        if (lbl == NULL || i >= (int)s_lib_alpha_count) {
            continue;
        }
        bool on = i == active;
        /* 422≈1.65x、256=1.0x：只放大当前首字母，避免字母轨横向溢出。 */
        lv_obj_set_style_transform_zoom(lbl, on ? 422 : 256, 0);
        lv_obj_set_style_text_color(lbl, cc(on ? HC_ORANGE : HC_MID_GREY), 0);
    }
}

/* 取显示名的首字符分组：拉丁转大写，汉字查拼音首字母，数字/标点归 #。 */
static char lib_alpha_key_for_name(const char *name)
{
    const unsigned char *p = (const unsigned char *)(name != NULL ? name : "");
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        ++p;
    }
    uint32_t cp = 0;
    if (*p < 0x80u) {
        cp = *p;
    } else if ((*p & 0xE0u) == 0xC0u && (p[1] & 0xC0u) == 0x80u) {
        cp = ((uint32_t)(*p & 0x1Fu) << 6) | (uint32_t)(p[1] & 0x3Fu);
    } else if ((*p & 0xF0u) == 0xE0u && (p[1] & 0xC0u) == 0x80u &&
               (p[2] & 0xC0u) == 0x80u) {
        cp = ((uint32_t)(*p & 0x0Fu) << 12) |
             ((uint32_t)(p[1] & 0x3Fu) << 6) | (uint32_t)(p[2] & 0x3Fu);
    }
    if (cp >= 'a' && cp <= 'z') {
        return (char)(cp - 'a' + 'A');
    }
    if (cp >= 'A' && cp <= 'Z') {
        return (char)cp;
    }
    char py = song_sort_pinyin_initial(cp);
    if (py >= 'A' && py <= 'Z') {
        return py;
    }
    return '#';
}

static void lib_alpha_build_index(uint32_t start, uint32_t count)
{
    for (int i = 0; i < LIB_ALPHA_MAX; ++i) {
        if (s_lib_alpha_lbl[i] != NULL) {
            lv_obj_add_flag(s_lib_alpha_lbl[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
    s_lib_alpha_count = 0;
    s_lib_alpha_active = -1;

    uint32_t group_first[27];
    for (int i = 0; i < 27; ++i) {
        group_first[i] = UINT32_MAX;
    }
    for (uint32_t i = 0; i < count; ++i) {
        char name[196] = "";
        const char *raw = "";
        if (s_lib_tab_idx == 0) {
            const playlist_dir_entry_t *de = playlist_dir_at(i);
            raw = (de != NULL) ? playlist_get_string(de->name_str) : "";
            snprintf(name, sizeof(name), "%s", raw);
        } else {
            const playlist_song_entry_t *se = playlist_song_at(start + i);
            raw = (se != NULL) ? playlist_get_string(se->name_str) : "";
            playlist_song_display_name(raw, name, sizeof(name));
        }
        char key = lib_alpha_key_for_name(name);
        int idx = (key >= 'A' && key <= 'Z') ? (key - 'A') : 26;
        if (group_first[idx] == UINT32_MAX) {
            group_first[idx] = i;
        }
    }
    char present_key[27];
    uint32_t present_first[27];
    int present_n = 0;
    for (int idx = 0; idx < 27; ++idx) {
        if (group_first[idx] != UINT32_MAX) {
            present_key[present_n] = (idx == 26) ? '#' : (char)('A' + idx);
            present_first[present_n] = group_first[idx];
            ++present_n;
        }
    }
    int out_n = present_n;
    if (out_n > LIB_ALPHA_MAX) {
        out_n = LIB_ALPHA_MAX;
    }
    s_lib_alpha_count = (uint8_t)out_n;
    for (int i = 0; i < out_n; ++i) {
        int src = i;
        if (present_n > LIB_ALPHA_MAX) {
            /* 均分采样并四舍五入，i=0 / 最后一个分别保留首尾。 */
            src = (int)(((uint32_t)i * (uint32_t)(present_n - 1) + 8u) / 17u);
        }
        s_lib_alpha_key[i] = present_key[src];
        s_lib_alpha_first[i] = present_first[src];
        lv_obj_t *lbl = s_lib_alpha_lbl[i];
        if (lbl == NULL) {
            continue;
        }
        char text[2] = {present_key[src], '\0'};
        lv_label_set_text(lbl, text);
        int step = LIB_ALPHA_H / out_n;
        int y = LIB_ALPHA_Y + i * step + (step - 16) / 2;
        lv_obj_set_pos(lbl, LIB_ALPHA_X + 8, y);
        lv_obj_remove_flag(lbl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_transform_zoom(lbl, 256, 0);
        lv_obj_set_style_text_color(lbl, cc(HC_MID_GREY), 0);
    }
    lib_alpha_style();
}

static void lib_refresh_rows(bool reset_scroll)
{
    if (s_lib_list == NULL || s_lib_spacer == NULL) {
        return;
    }
    s_lib_updating = true;
    uint32_t start = 0, count = 0;
    bool has = lib_view_bounds(&start, &count);
    if (!has) {
        count = 0;
    }
    uint32_t content_h = count > 0u ? count * ROW_H : 0u;
    s_lib_scroll_max = content_h > LIB_BODY_H ? (int32_t)(content_h - LIB_BODY_H) : 0;
    s_lib_thumb_h = 0;
    if (s_lib_scroll_max > 0) {
        s_lib_thumb_h = (int32_t)(((int64_t)LIB_SCROLL_TRACK_H * LIB_BODY_H) / content_h);
        if (s_lib_thumb_h < LIB_THUMB_MIN_H) {
            s_lib_thumb_h = LIB_THUMB_MIN_H;
        }
        if (s_lib_thumb_h > LIB_SCROLL_TRACK_H) {
            s_lib_thumb_h = LIB_SCROLL_TRACK_H;
        }
    }
    lv_obj_set_height(s_lib_spacer, (int32_t)(count > 0u ? content_h : 1u));
    lv_obj_update_layout(s_lib_list);
    int32_t sy = lv_obj_get_scroll_y(s_lib_list);
    if (sy < 0) {
        sy = 0;
    }
    if (sy > s_lib_scroll_max) {
        sy = s_lib_scroll_max;
    }
    if (reset_scroll) {
        lv_obj_scroll_to_y(s_lib_list, 0, LV_ANIM_OFF);
        sy = 0;
        s_lib_first = 0;
    } else {
        uint32_t first = sy > 0 ? (uint32_t)sy / ROW_H : 0u;
        uint32_t max_first = count > LIB_ROWS ? count - LIB_ROWS : 0u;
        if (first > max_first) {
            first = max_first;
        }
        s_lib_first = first;
    }
    uint32_t first = s_lib_first;
    uint32_t dirs = playlist_dir_count();
    for (int slot = 0; slot < LIB_ROWS; ++slot) {
        lv_obj_t *row = s_lib_row[slot];
        if (row == NULL) {
            continue;
        }
        uint32_t local = first + (uint32_t)slot;
        if (local >= count) {
            lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
            s_lib_row_kind[slot] = -1;
            continue;
        }
        lv_obj_remove_flag(row, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(row, 0, (int32_t)(local * ROW_H));
        char num[16], title[196], tag[16];
        bool selected = false;
        if (s_lib_tab_idx == 0) {
            uint32_t di = first + (uint32_t)slot;
            s_lib_row_kind[slot] = 0;
            s_lib_row_idx[slot] = di;
            const playlist_dir_entry_t *de = (di < dirs) ? playlist_dir_at(di) : NULL;
            const char *dn = (de != NULL) ? playlist_get_string(de->name_str) : "";
            snprintf(num, sizeof(num), "%02u", (unsigned)(di + 1u));
            playlist_song_display_name(dn, title, sizeof(title));
            /* 目录行只保留名称和进入箭头，右侧类型字样不再显示。 */
            snprintf(tag, sizeof(tag), ">");
        } else {
            uint32_t gi = start + first + (uint32_t)slot;
            s_lib_row_kind[slot] = 1;
            s_lib_row_idx[slot] = gi;
            const playlist_song_entry_t *se = playlist_song_at(gi);
            const char *raw = (se != NULL) ? playlist_get_string(se->name_str) : "";
            selected = s_status.has_song && gi == s_status.cur_global;
            snprintf(num, sizeof(num), "%02u", (unsigned)(gi + 1u));
            playlist_song_display_name(raw, title, sizeof(title));
            const char *dot = strrchr(raw, '.');
            if (dot != NULL && dot[1] != '\0') {
                snprintf(tag, sizeof(tag), "%s", dot + 1);
            } else {
                snprintf(tag, sizeof(tag), "音频");
            }
        }
        label_set_if_changed(s_lib_row_num[slot], num);
        label_set_if_changed(s_lib_row_title[slot], title);
        label_set_if_changed(s_lib_row_tag[slot], tag);
        lv_obj_set_style_bg_color(row, cc(selected ? HC_INK : HC_PAPER), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_text_color(s_lib_row_title[slot], cc(selected ? HC_PAPER : HC_INK), 0);
        lv_obj_set_style_text_color(s_lib_row_num[slot], cc(selected ? HC_ORANGE : HC_MUTED), 0);
        lv_obj_set_style_text_color(s_lib_row_tag[slot], cc(selected ? HC_ORANGE : HC_MUTED), 0);
    }
    if (s_lib_empty != NULL) {
        if (count == 0u) {
            lv_obj_remove_flag(s_lib_empty, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_lib_empty, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_lib_scroll_thumb != NULL) {
        if (s_lib_thumb_h > 0) {
            lv_obj_set_height(s_lib_scroll_thumb, s_lib_thumb_h);
        }
    }
    lib_scroll_update_visuals(sy);
    if (reset_scroll) {
        lib_alpha_build_index(start, count);
    }
    lib_alpha_style();
    s_lib_updating = false;
}

static void lib_tab_style(void)
{
    for (int i = 0; i < 2; ++i) {
        if (s_lib_tab[i] == NULL) {
            continue;
        }
        bool active = i == (int)s_lib_tab_idx;
        lv_obj_set_style_bg_color(s_lib_tab[i], cc(active ? HC_INK : HC_PAPER), 0);
        lv_obj_set_style_bg_opa(s_lib_tab[i], LV_OPA_COVER, 0);
        lv_obj_set_style_text_color(s_lib_tab_lbl[i], cc(active ? HC_PAPER : HC_INK), 0);
    }
}

static void lib_scroll_cb(lv_event_t *e)
{
    (void)e;
    if (s_lib_updating || s_page != PAGE_LIBRARY) {
        return;
    }
    lib_refresh_rows(false);
}

static void lib_scroll_to_local(uint32_t local)
{
    if (s_lib_list == NULL) {
        return;
    }
    uint32_t start = 0;
    uint32_t count = 0;
    if (!lib_view_bounds(&start, &count) || count == 0u) {
        return;
    }
    if (local >= count) {
        local = count - 1u;
    }
    int32_t y = (int32_t)(local * ROW_H);
    if (y < 0) {
        y = 0;
    }
    if (y > s_lib_scroll_max) {
        y = s_lib_scroll_max;
    }
    s_lib_updating = true;
    lv_obj_scroll_to_y(s_lib_list, y, LV_ANIM_OFF);
    s_lib_updating = false;
    lib_refresh_rows(false);
}

static void lib_scroll_drag_to(int32_t pointer_y)
{
    if (s_lib_scroll_thumb == NULL || s_lib_thumb_h <= 0 || s_lib_scroll_max <= 0) {
        return;
    }
    int32_t top_min = LIB_SCROLL_TRACK_Y;
    int32_t top_max = top_min + LIB_SCROLL_TRACK_H - s_lib_thumb_h;
    int32_t top = pointer_y - s_lib_scroll_grab_y;
    if (top < top_min) {
        top = top_min;
    }
    if (top > top_max) {
        top = top_max;
    }
    s_lib_thumb_y = top;
    lv_obj_set_y(s_lib_scroll_thumb, top);
    int32_t travel = LIB_SCROLL_TRACK_H - s_lib_thumb_h;
    int32_t sy = 0;
    if (travel > 0) {
        sy = (int32_t)(((int64_t)(top - top_min) * s_lib_scroll_max) / travel);
    }
    s_lib_updating = true;
    lv_obj_scroll_to_y(s_lib_list, sy, LV_ANIM_OFF);
    s_lib_updating = false;
    lib_refresh_rows(false);
}

/* 透明热区在滚动条上方：支持拖滑块、拖槽兜底以及点槽跳转。 */
static void lib_scroll_hit_cb(lv_event_t *e)
{
    if (s_page != PAGE_LIBRARY) {
        return;
    }
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_lib_scroll_dragging = false;
        return;
    }
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING) {
        return;
    }
    if (s_lib_scroll_max <= 0 || s_lib_thumb_h <= 0) {
        return;
    }
    lv_indev_t *indev = lv_indev_get_act();
    if (indev == NULL) {
        return;
    }
    lv_point_t pt;
    lv_indev_get_point(indev, &pt);
    if (code == LV_EVENT_PRESSED) {
        if (pt.y >= s_lib_thumb_y && pt.y < s_lib_thumb_y + s_lib_thumb_h) {
            s_lib_scroll_grab_y = pt.y - s_lib_thumb_y;
        } else {
            /* 点在槽上：以指针为滑块中心，再进入拖拽。 */
            s_lib_scroll_grab_y = s_lib_thumb_h / 2;
        }
        s_lib_scroll_dragging = true;
    }
    if (s_lib_scroll_dragging) {
        lib_scroll_drag_to(pt.y);
    }
}

static void lib_alpha_pick(int32_t pointer_y)
{
    if (s_lib_alpha_count == 0u) {
        return;
    }
    int step = LIB_ALPHA_H / (int)s_lib_alpha_count;
    if (step <= 0) {
        return;
    }
    int idx = (pointer_y - LIB_ALPHA_Y) / step;
    if (idx < 0) {
        idx = 0;
    }
    if (idx >= (int)s_lib_alpha_count) {
        idx = (int)s_lib_alpha_count - 1;
    }
    if (s_lib_alpha_touching && idx == (int)s_lib_alpha_active) {
        return;
    }
    s_lib_alpha_touching = true;
    s_lib_alpha_active = (int8_t)idx;
    lib_alpha_style();
    lib_scroll_to_local(s_lib_alpha_first[idx]);
}

/* 透明字母轨：按住或纵向拖动时直接定位该字母分组的首项。 */
static void lib_alpha_hit_cb(lv_event_t *e)
{
    if (s_page != PAGE_LIBRARY) {
        return;
    }
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (s_lib_alpha_touching) {
            s_lib_alpha_touching = false;
            lib_alpha_style();
        }
        return;
    }
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING) {
        return;
    }
    lv_indev_t *indev = lv_indev_get_act();
    if (indev == NULL) {
        return;
    }
    lv_point_t pt;
    lv_indev_get_point(indev, &pt);
    lib_alpha_pick(pt.y);
}

static void lib_row_cb(lv_event_t *e)
{
    int slot = (int)(intptr_t)lv_event_get_user_data(e);
    if (slot < 0 || slot >= LIB_ROWS) {
        return;
    }
    if (s_lib_row_kind[slot] == 0) {
        uint32_t target = 0;
        const playlist_dir_entry_t *de = playlist_dir_at(s_lib_row_idx[slot]);
        if (de != NULL) {
            target = de->song_start;
        }
        s_lib_tab_idx = 1;
        lib_tab_style();
        lib_refresh_rows(true);
        lib_scroll_to_local(target);
    } else if (s_lib_row_kind[slot] == 1) {
        uint32_t gi = s_lib_row_idx[slot];
        sheet_close_animated();
        player_controller_play_song(gi);
        s_status_force = true;
    }
}

static void lib_tab_cb(lv_event_t *e)
{
    uint8_t tab = (uint8_t)(intptr_t)lv_event_get_user_data(e);
    if (tab > 1 || s_page != PAGE_LIBRARY) {
        return;
    }
    s_lib_tab_idx = tab;
    lib_tab_style();
    lib_refresh_rows(true);
}

static void library_open(void)
{
    overlay_destroy_only();
    s_page = PAGE_LIBRARY;
    /* 默认直接看全库；文件夹页签仍可切换并按名称查看目录。 */
    s_lib_tab_idx = 1;
    s_lib_first = UINT32_MAX;
    s_lib_scroll_max = 0;
    s_lib_thumb_h = 0;
    s_lib_thumb_y = 0;
    s_lib_scroll_dragging = false;
    s_lib_alpha_touching = false;
    s_lib_alpha_active = -1;
    s_lib_alpha_count = 0;

    s_overlay = lv_obj_create(lv_scr_act());
    lv_obj_remove_style_all(s_overlay);
    lv_obj_set_pos(s_overlay, 0, 0);
    lv_obj_set_size(s_overlay, HW, HH);
    lv_obj_set_style_bg_color(s_overlay, cc(HC_INK), 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_70, 0);
    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_overlay, gesture_cb, LV_EVENT_ALL, NULL);

    lv_obj_t *drawer = lv_obj_create(s_overlay);
    lv_obj_remove_style_all(drawer);
    lv_obj_set_pos(drawer, 0, 0);
    lv_obj_set_size(drawer, LIB_W, HH);
    lv_obj_set_style_bg_color(drawer, cc(HC_PAPER), 0);
    lv_obj_set_style_bg_opa(drawer, LV_OPA_COVER, 0);
    /* 抽屉面板吃掉空白点击，只有右侧露出的 56px 区左滑才是返回。 */
    lv_obj_add_flag(drawer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(drawer, LV_OBJ_FLAG_SCROLLABLE);

    const lv_font_t *f_body = harmonia_font_cjk();
    const lv_font_t *f_mono = &font_grid_mono_14;
    /* 页签取代旧“曲库 / 根目录 / 文件夹”路径行，去掉序号且只保留两项。 */
    static const char *const k_tabs[2] = {"文件夹", "全部曲目"};
    for (int i = 0; i < 2; ++i) {
        int x = i * 202;
        int w = 202;
        s_lib_tab[i] = lv_obj_create(drawer);
        lv_obj_remove_style_all(s_lib_tab[i]);
        lv_obj_set_pos(s_lib_tab[i], x, 0);
        lv_obj_set_size(s_lib_tab[i], w, LIB_TAB_H);
        lv_obj_set_style_bg_opa(s_lib_tab[i], LV_OPA_COVER, 0);
        lv_obj_add_flag(s_lib_tab[i], LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(s_lib_tab[i], LV_OBJ_FLAG_SCROLLABLE);
        s_lib_tab_lbl[i] = label_make(s_lib_tab[i], 0, 14, w, k_tabs[i], f_body, HC_INK, false, LV_TEXT_ALIGN_CENTER);
        /* 页签字号放大 50%（16 * 1.5 = 24px）：围绕文本中心缩放，46px 页签仍居中。 */
        lv_obj_set_style_transform_pivot_x(s_lib_tab_lbl[i], w / 2, 0);
        lv_obj_set_style_transform_pivot_y(s_lib_tab_lbl[i], 9, 0);
        lv_obj_set_style_transform_zoom(s_lib_tab_lbl[i], 384, 0);
        lv_obj_add_event_cb(s_lib_tab[i], lib_tab_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
    hline(drawer, 0, LIB_TAB_H, LIB_W);

    s_lib_list = lv_obj_create(drawer);
    lv_obj_remove_style_all(s_lib_list);
    lv_obj_set_pos(s_lib_list, 0, LIB_BODY_Y);
    lv_obj_set_size(s_lib_list, LIB_LIST_W, LIB_BODY_H);
    lv_obj_add_flag(s_lib_list, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_lib_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_lib_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_lib_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(s_lib_list, lib_scroll_cb, LV_EVENT_SCROLL, NULL);

    s_lib_spacer = lv_obj_create(s_lib_list);
    lv_obj_remove_style_all(s_lib_spacer);
    lv_obj_set_pos(s_lib_spacer, 0, 0);
    lv_obj_set_size(s_lib_spacer, 1, 1);
    lv_obj_remove_flag(s_lib_spacer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_lib_spacer, LV_OBJ_FLAG_SCROLLABLE);

    for (int slot = 0; slot < LIB_ROWS; ++slot) {
        int y = slot * ROW_H;
        lv_obj_t *row = lv_obj_create(s_lib_list);
        s_lib_row[slot] = row;
        lv_obj_remove_style_all(row);
        lv_obj_set_pos(row, 0, y);
        lv_obj_set_size(row, LIB_LIST_W, ROW_H);
        lv_obj_set_style_bg_color(row, cc(HC_PAPER), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(row, lib_row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)slot);
        s_lib_row_num[slot] = label_make(row, 6, 17, 26, "01", f_mono, HC_MUTED, false, LV_TEXT_ALIGN_LEFT);
        /* 原路径列已删除，歌曲名/目录名用满 x=36..296 的 260px 宽度。 */
        s_lib_row_title[slot] = label_make(row, 36, 17, 260, "", f_body, HC_INK, true, LV_TEXT_ALIGN_LEFT);
        s_lib_row_tag[slot] = label_make(row, 304, 17, 40, "", f_body, HC_MUTED, true, LV_TEXT_ALIGN_RIGHT);
        deco_rect(row, 0, ROW_H - 1, LIB_LIST_W, 1, HC_SECONDARY, false);
    }
    s_lib_empty = label_make(drawer, 42, 224, 320, "暂无可播曲目\n请重新扫描曲库", f_body, HC_MID_GREY, false, LV_TEXT_ALIGN_CENTER);

    /* 自定义竖滚条：12px 黑滑块 + 4px 橙帽，槽不会被 LVGL 原生滚动条盖住。 */
    s_lib_scroll_track = deco_rect(drawer, LIB_SCROLL_TRACK_X, LIB_SCROLL_TRACK_Y, LIB_SCROLL_TRACK_W,
                                   LIB_SCROLL_TRACK_H, HC_SECONDARY, false);
    s_lib_scroll_thumb = deco_rect(drawer, LIB_SCROLL_TRACK_X, LIB_SCROLL_TRACK_Y, LIB_SCROLL_TRACK_W,
                                   LIB_THUMB_MIN_H, HC_INK, false);
    deco_rect(s_lib_scroll_thumb, 0, 0, LIB_SCROLL_TRACK_W, 4, HC_ORANGE, false);

    /* 动态字母索引的控件池：内容每次刷新时决定显示哪些字母与纵向间距。 */
    for (int i = 0; i < LIB_ALPHA_MAX; ++i) {
        lv_obj_t *lbl = label_make(drawer, LIB_ALPHA_X + 8, LIB_ALPHA_Y, 20, "A", f_mono, HC_MID_GREY, false, LV_TEXT_ALIGN_CENTER);
        s_lib_alpha_lbl[i] = lbl;
        lv_obj_set_style_transform_pivot_x(lbl, 10, 0);
        lv_obj_set_style_transform_pivot_y(lbl, 8, 0);
        lv_obj_add_flag(lbl, LV_OBJ_FLAG_HIDDEN);
    }
    s_lib_scroll_hit = hit_area(drawer, LIB_SCROLL_HIT_X, LIB_BODY_Y, LIB_SCROLL_HIT_W, LIB_BODY_H, NULL, NULL);
    lv_obj_add_event_cb(s_lib_scroll_hit, lib_scroll_hit_cb, LV_EVENT_ALL, NULL);
    s_lib_alpha_hit = hit_area(drawer, LIB_ALPHA_X, LIB_ALPHA_Y, LIB_ALPHA_W, HH - LIB_ALPHA_Y, NULL, NULL);
    lv_obj_add_event_cb(s_lib_alpha_hit, lib_alpha_hit_cb, LV_EVENT_ALL, NULL);

    lib_tab_style();
    lib_refresh_rows(true);
    events_bubble_recursive(s_overlay);
}

/* ------------------------------------------------------------------ */
/* 全屏歌词                                                            */
/* ------------------------------------------------------------------ */
/*
 * 参考 G:\歌词分行.txt：同一句里先出现拉丁字母、随后出现汉字时，在首个汉字前
 * 断行；若前面还留着空格或“/”“|”，断行时一并去掉。没有汉字的纯英文、以及
 * 纯中文仍保持原样。这里用 UTF-8 解码后的码点判断汉字，避免把其它三字节字符
 * 当成汉字误拆。
 */
static size_t lyrics_bilingual_split_pos(const char *src, size_t len)
{
    bool has_latin = false;
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x80u) {
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
                has_latin = true;
            }
            ++i;
            continue;
        }
        size_t char_len = 0;
        uint32_t cp = 0;
        if ((c & 0xE0u) == 0xC0u) {
            char_len = 2u;
            cp = (uint32_t)(c & 0x1Fu);
        } else if ((c & 0xF0u) == 0xE0u) {
            char_len = 3u;
            cp = (uint32_t)(c & 0x0Fu);
        } else if ((c & 0xF8u) == 0xF0u) {
            char_len = 4u;
            cp = (uint32_t)(c & 0x07u);
        } else {
            ++i;
            continue;
        }
        if (i + char_len > len) {
            break;
        }
        bool valid = true;
        for (size_t k = 1; k < char_len; ++k) {
            unsigned char cc = (unsigned char)src[i + k];
            if ((cc & 0xC0u) != 0x80u) {
                valid = false;
                break;
            }
            cp = (cp << 6) | (uint32_t)(cc & 0x3Fu);
        }
        if (!valid) {
            ++i;
            continue;
        }
        bool han = (cp >= 0x3400u && cp <= 0x4DBFu) || (cp >= 0x4E00u && cp <= 0x9FFFu);
        if (has_latin && han) {
            return i;
        }
        i += char_len;
    }
    return SIZE_MAX;
}

static size_t lyrics_copy_sanitized(char *out, size_t n, size_t cap,
                                    const char *src, size_t len)
{
    for (size_t i = 0; i < len && n + 1u < cap; ++i) {
        char ch = src[i];
        if (ch == '\r' || ch == '\n' || ch == '\t') {
            ch = ' ';
        }
        out[n++] = ch;
    }
    out[n] = '\0';
    return n;
}

static void lyrics_entry_text(const lyrics_t *lyr, const lyrics_line_t *line, char *out, size_t cap)
{
    if (out == NULL || cap == 0u) {
        return;
    }
    out[0] = '\0';
    if (lyr == NULL || line == NULL || lyr->text == NULL) {
        return;
    }
    size_t n = 0;
    if (line->len_line1 > 0u) {
        const char *src = lyr->text + line->off_line1;
        size_t len = line->len_line1;
        size_t split = lyrics_bilingual_split_pos(src, len);
        size_t head_len = (split == SIZE_MAX) ? len : split;
        if (split != SIZE_MAX || line->len_line2 > 0u) {
            while (head_len > 0u && (src[head_len - 1u] == ' ' ||
                                     src[head_len - 1u] == '/' ||
                                     src[head_len - 1u] == '|')) {
                --head_len;
            }
        }
        n = lyrics_copy_sanitized(out, n, cap, src, head_len);
        if (split != SIZE_MAX && n + 1u < cap) {
            out[n++] = '\n';
            out[n] = '\0';
            n = lyrics_copy_sanitized(out, n, cap, src + split, len - split);
        }
    }
    if (line->len_line2 > 0u) {
        /* 显式翻译行无条件另起一行；不再二次扫描，避免把“QQ音乐…”拆坏。 */
        while (n > 0u && (out[n - 1u] == ' ' || out[n - 1u] == '/' || out[n - 1u] == '|')) {
            --n;
        }
        out[n] = '\0';
        if (n > 0u && n + 1u < cap) {
            out[n++] = '\n';
            out[n] = '\0';
        }
        n = lyrics_copy_sanitized(out, n, cap, lyr->text + line->off_line2, line->len_line2);
    }
    out[n] = '\0';
}

static void lyrics_scroll_anim_exec(void *var, int32_t v)
{
    if (s_lyr_scroll != NULL && var == (void *)s_lyr_scroll) {
        lv_obj_set_y(s_lyr_scroll, v);
    }
}

static void lyrics_show_message(const char *msg)
{
    if (s_lyr_scroll != NULL) {
        lv_anim_delete(s_lyr_scroll, lyrics_scroll_anim_exec);
        lv_obj_add_flag(s_lyr_scroll, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_lyr_tick_l != NULL) {
        lv_obj_add_flag(s_lyr_tick_l, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_lyr_tick_r != NULL) {
        lv_obj_add_flag(s_lyr_tick_r, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_lyr_message != NULL) {
        label_set_if_changed(s_lyr_message, msg);
        lv_obj_remove_flag(s_lyr_message, LV_OBJ_FLAG_HIDDEN);
    }
    s_lyr_window_start = -1;
    s_lyr_window_count = 0u;
}

/*
 * 窗口内放 11 条歌词；每条按自身文本换行后的真实高度顺序排版，再令当前
 * 歌词块的中心对齐屏幕中心。切到相邻歌词时仍以 320ms ease-out 滑动；
 * 快速跳转/换歌直接定位，避免跨越多行时的长距离拖尾。
 *
 * 注意：缩放不参与 LVGL 排版，所以字号的 1.5 倍放大统一通过 transform_zoom
 * 完成，并按缩放比例收窄排版宽度；行距也要把缩放后的视觉高度计入，不能只
 * 累加排版高度，否则放大后的相邻行会重叠。换行高度必须等布局刷新后再读。
 */
static void lyrics_render_window(const lyrics_t *lyr, int32_t cur, bool animate)
{
    if (s_lyr_scroll == NULL || s_lyr_text_buf == NULL) {
        return;
    }
    int32_t count = (int32_t)lyr->count;
    int32_t first = cur - LYR_CENTER_ROW;
    int32_t max_first = count > LYR_ROWS ? count - LYR_ROWS : 0;
    if (first < 0) {
        first = 0;
    }
    if (first > max_first) {
        first = max_first;
    }
    uint16_t row_zoom[LYR_ROWS] = {0};
    for (int j = 0; j < LYR_ROWS; ++j) {
        lv_obj_t *lbl = s_lyr_row[j];
        if (lbl == NULL) {
            continue;
        }
        int32_t li = first + j;
        if (li >= 0 && li < count) {
            lyrics_entry_text(lyr, &lyr->lines[li], s_lyr_text_buf, LYR_TEXT_BUF_CAP);
            label_set_if_changed(lbl, s_lyr_text_buf);
            lv_obj_remove_flag(lbl, LV_OBJ_FLAG_HIDDEN);
            int d = abs((int)li - (int)cur);
            uint32_t color = HC_MUTED;
            uint16_t zoom = 338;
            if (d == 0) {
                /* 原字号整体放大 50%：328→492、256→384、240→360、225→338（四舍五入）。 */
                color = HC_INK;
                zoom = 492;
            } else if (d == 1) {
                color = 0x5E5D58u;
                zoom = 384;
            } else if (d == 2) {
                color = 0x8C8982u;
                zoom = 360;
            }
            row_zoom[j] = zoom;
            /* 所有字号都大于 1.0x：先收窄排版宽度，放大后的视觉宽度仍落在视口内。 */
            int32_t label_w = LYR_VIEW_W - 8;
            if (zoom > 256u) {
                label_w = label_w * 256 / (int32_t)zoom;
            }
            lv_obj_set_width(lbl, label_w);
            lv_obj_set_x(lbl, (LYR_VIEW_W - label_w) / 2);
            lv_obj_set_style_transform_pivot_x(lbl, label_w / 2, 0);
            lv_obj_set_style_text_color(lbl, cc(color), 0);
            lv_obj_set_style_transform_zoom(lbl, zoom, 0);
        } else {
            lv_obj_add_flag(lbl, LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* 文本/宽度变化只标了自身尺寸；先跑一次布局，读到的才是换行后的高度。 */
    lv_obj_update_layout(s_lyr_scroll);
    int32_t cursor = 0;
    int32_t cur_center = 0;
    for (int j = 0; j < LYR_ROWS; ++j) {
        lv_obj_t *lbl = s_lyr_row[j];
        if (lbl == NULL || lv_obj_has_flag(lbl, LV_OBJ_FLAG_HIDDEN)) {
            continue;
        }
        int32_t row_h = lv_obj_get_height(lbl);
        int32_t zoom = row_zoom[j];
        /* 布局高度只包含未缩放文本；放大后的视觉块向上下各扩 (vis_h-row_h)/2。 */
        int32_t vis_h = (row_h * zoom + 128) / 256;
        lv_obj_set_y(lbl, cursor + (vis_h - row_h) / 2);
        /* 单行与折成多行的歌词都围绕自身块中心缩放。 */
        lv_obj_set_style_transform_pivot_y(lbl, row_h / 2, 0);
        if (first + j == cur) {
            cur_center = cursor + vis_h / 2;
        }
        cursor += vis_h + LYR_ITEM_GAP;
    }
    int32_t total_h = cursor > LYR_ITEM_GAP ? cursor - LYR_ITEM_GAP : LYR_VIEW_H;
    lv_obj_set_height(s_lyr_scroll, total_h);
    int32_t target_y = LYR_CENTER_Y - cur_center;
    lv_obj_remove_flag(s_lyr_scroll, LV_OBJ_FLAG_HIDDEN);
    if (s_lyr_message != NULL) {
        lv_obj_add_flag(s_lyr_message, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_lyr_tick_l != NULL) {
        lv_obj_remove_flag(s_lyr_tick_l, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_lyr_tick_r != NULL) {
        lv_obj_remove_flag(s_lyr_tick_r, LV_OBJ_FLAG_HIDDEN);
    }
    /* 动画可能在上一行步进途中被新目标打断；从当前真实 y 接管，避免视觉跳变。 */
    int32_t from_y = lv_obj_get_y(s_lyr_scroll);
    lv_anim_delete(s_lyr_scroll, lyrics_scroll_anim_exec);
    lv_obj_set_y(s_lyr_scroll, target_y);
    int32_t old_first = s_lyr_window_start;
    int32_t old_count = (int32_t)s_lyr_window_count;
    int32_t old_cur = s_lyr_last_idx;
    bool can_slide = animate && old_first >= 0 && old_count > 0 &&
                     old_cur >= 0 && cur >= old_first && cur < old_first + old_count &&
                     cur != old_cur;
    if (can_slide) {
        if (from_y != target_y) {
            lv_obj_set_y(s_lyr_scroll, from_y);
            lv_anim_t a;
            lv_anim_init(&a);
            lv_anim_set_var(&a, s_lyr_scroll);
            lv_anim_set_exec_cb(&a, lyrics_scroll_anim_exec);
            lv_anim_set_values(&a, from_y, target_y);
            lv_anim_set_duration(&a, 320u);
            lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
            (void)lv_anim_start(&a);
        }
    }
    s_lyr_window_start = first;
    s_lyr_window_count = (uint32_t)(count < LYR_ROWS ? count : LYR_ROWS);
}

static void lyrics_update(void)
{
    if (s_page != PAGE_LYRICS || s_overlay == NULL || s_lyr_row[0] == NULL) {
        return;
    }
    uint32_t pos_ms = mp3_player_get_position_ms();
    /* 非递归互斥锁：先单独取状态，再持锁读当前歌词；锁内不可调用会再次取锁的 API。
       state 与加锁之间可能完成一次歌词切换，因此下面还要比较 last_state。 */
    lyrics_state_t state = lyrics_get_state();
    uint32_t gen = lyrics_view_lock();
    const lyrics_t *lyr = lyrics_get_current();
    bool ok = (state == LYRICS_STATE_OK && lyr != NULL && lyr->count > 0u && config_store_get_lyrics());
    if (ok) {
        int32_t cur = lyrics_find_at(lyr, pos_ms);
        if (gen != s_lyr_last_gen || cur != s_lyr_last_idx || s_lyr_last_state != (int32_t)state) {
            bool same_song = (gen == s_lyr_last_gen && s_lyr_last_state == (int32_t)state);
            int32_t show_cur = cur < 0 ? 0 : cur;
            if ((uint32_t)show_cur >= lyr->count) {
                show_cur = (int32_t)lyr->count - 1;
            }
            lyrics_render_window(lyr, show_cur, same_song);
            s_lyr_last_gen = gen;
            s_lyr_last_idx = cur;
            s_lyr_last_state = (int32_t)state;
        }
    } else if (gen != s_lyr_last_gen || s_lyr_last_state != (int32_t)state || s_lyr_last_idx != -1) {
        const char *msg;
        if (!config_store_get_lyrics()) {
            msg = "歌词已关闭";
        } else if (state == LYRICS_STATE_NO_FILE) {
            msg = "未找到歌词";
        } else if (state == LYRICS_STATE_INVALID) {
            msg = "无定时歌词";
        } else {
            msg = "正在加载歌词";
        }
        lyrics_show_message(msg);
        s_lyr_last_gen = gen;
        s_lyr_last_idx = -1;
        s_lyr_last_state = (int32_t)state;
    }
    lyrics_view_unlock();
}

static void lyrics_open(void)
{
    overlay_destroy_only();
    s_page = PAGE_LYRICS;
    s_lyr_last_gen = UINT32_MAX;
    s_lyr_last_idx = -999;
    s_lyr_last_state = -999;
    s_lyr_window_start = -1;
    s_lyr_window_count = 0u;
    make_overlay();
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_overlay, gesture_cb, LV_EVENT_ALL, NULL);

    const lv_font_t *f_body = harmonia_font_cjk();

    /* 不再保留顶部歌曲信息；整屏视口裁切内部内容，滚动后上下自然滑出屏幕。 */
    lv_obj_t *clip = lv_obj_create(s_overlay);
    lv_obj_remove_style_all(clip);
    lv_obj_set_pos(clip, LYR_VIEW_X, LYR_VIEW_Y);
    lv_obj_set_size(clip, LYR_VIEW_W, LYR_VIEW_H);
    lv_obj_remove_flag(clip, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(clip, LV_OBJ_FLAG_CLICKABLE);
    s_lyr_scroll = lv_obj_create(clip);
    lv_obj_remove_style_all(s_lyr_scroll);
    lv_obj_set_pos(s_lyr_scroll, 0, LYR_CENTER_Y);
    lv_obj_set_size(s_lyr_scroll, LYR_VIEW_W, LYR_VIEW_H);
    lv_obj_remove_flag(s_lyr_scroll, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_lyr_scroll, LV_OBJ_FLAG_CLICKABLE);
    for (int j = 0; j < LYR_ROWS; ++j) {
        lv_obj_t *lbl = label_make(s_lyr_scroll, 4, 0, LYR_VIEW_W - 8, "", f_body,
                                   HC_MID_GREY, false, LV_TEXT_ALIGN_CENTER);
        /* 长句按视口宽度换行；高度保持 LV_SIZE_CONTENT，由文本与行距自动决定。 */
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_line_space(lbl, LYR_WRAP_LINE_SPACE, 0);
        lv_obj_set_style_transform_pivot_x(lbl, (LYR_VIEW_W - 8) / 2, 0);
        lv_obj_set_style_transform_pivot_y(lbl, 9, 0);
        s_lyr_row[j] = lbl;
    }
    /* 当前行两侧的小橙标，仅作视觉锚点；不属于进度条。 */
    s_lyr_tick_l = deco_rect(s_overlay, 8, LYR_CENTER_Y - 1, 8, 3, HC_ORANGE, false);
    s_lyr_tick_r = deco_rect(s_overlay, HW - 20, LYR_CENTER_Y - 1, 8, 3, HC_ORANGE, false);
    s_lyr_message = label_make(s_overlay, LYR_VIEW_X, LYR_CENTER_Y - 9, LYR_VIEW_W, "", f_body, HC_MID_GREY, false,
                               LV_TEXT_ALIGN_CENTER);
    lv_obj_add_flag(s_lyr_message, LV_OBJ_FLAG_HIDDEN);
    events_bubble_recursive(s_overlay);
    power_service_set_lyrics_showing(true);
    lyrics_update();
}

/* ------------------------------------------------------------------ */
/* 设置九宫格 + 音量限制确认                                           */
/* ------------------------------------------------------------------ */
static void settings_refresh_values(void)
{
    if (s_page != PAGE_SETTINGS || s_set_val[0] == NULL) {
        return;
    }
    char buf[64];
    label_set_if_changed(s_set_val[0], "USB / 声卡模式");
    snprintf(buf, sizeof(buf), "滤波 %s", filter_short(config_store_get_dac_filter()));
    label_set_if_changed(s_set_val[1], buf);
    label_set_if_changed(s_set_val[2], config_store_get_volume_unlock() ? "已解除" : "受保护");
    bool bt = bt_service_is_enabled();
    label_set_if_changed(s_set_val[3], bt ? (bt_service_is_connected() ? "已连接" : "已开启") : "已关闭");
    label_set_if_changed(s_set_val[4], config_store_get_time_24h() ? "24 小时制" : "12 小时制");
    label_set_if_changed(s_set_val[5], config_store_get_batt_care() ? "保护中" : "已关闭");
    label_set_if_changed(s_set_val[6], config_store_get_lyrics() ? "已开启" : "已关闭");
    sleep_text(buf, sizeof(buf));
    label_set_if_changed(s_set_val[7], buf);
    label_set_if_changed(s_set_val[8], "返回播放器");
}

static void confirm_close(void)
{
    if (s_confirm != NULL) {
        lv_obj_del(s_confirm);
        s_confirm = NULL;
    }
}

static void confirm_cancel_cb(lv_event_t *e)
{
    (void)e;
    confirm_close();
}

static void confirm_ok_cb(lv_event_t *e)
{
    (void)e;
    confirm_close();
    volume_unlock_apply();
    settings_refresh_values();
}

static void confirm_volume_unlock(void)
{
    if (s_confirm != NULL || s_page != PAGE_SETTINGS) {
        return;
    }
    const lv_font_t *f_body = harmonia_font_cjk();
    s_confirm = lv_obj_create(lv_scr_act());
    lv_obj_remove_style_all(s_confirm);
    lv_obj_set_pos(s_confirm, 0, 0);
    lv_obj_set_size(s_confirm, HW, HH);
    lv_obj_set_style_bg_color(s_confirm, cc(HC_INK), 0);
    lv_obj_set_style_bg_opa(s_confirm, LV_OPA_70, 0);
    lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_confirm, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *box = lv_obj_create(s_confirm);
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, 60, 135);
    /* 三行说明（CJK 16，行高 18）与按钮之间留 16px。 */
    lv_obj_set_size(box, 340, 190);
    lv_obj_set_style_bg_color(box, cc(HC_PAPER), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, cc(HC_INK), 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_add_flag(box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);

    label_make(box, 20, 16, 300, "警告 / 03", f_body, HC_ORANGE, false, LV_TEXT_ALIGN_LEFT);
    bool unlocking = !config_store_get_volume_unlock();
    label_make(box, 20, 40, 300, unlocking ? "解除音量上限?" : "恢复音量上限?", f_body, HC_INK, false, LV_TEXT_ALIGN_LEFT);
    label_make(box, 20, 68, 300,
               unlocking ? "1. 请先调低音量\n2. 注意听力与设备安全\n重启后仍然生效"
                         : "安全音量上限已恢复\n输出将受配置上限保护",
               f_body, HC_INK, false, LV_TEXT_ALIGN_LEFT);

    lv_obj_t *cancel = lv_obj_create(box);
    lv_obj_remove_style_all(cancel);
    lv_obj_set_pos(cancel, 20, 138);
    lv_obj_set_size(cancel, 142, 36);
    lv_obj_set_style_bg_opa(cancel, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(cancel, cc(HC_INK), 0);
    lv_obj_set_style_border_width(cancel, 1, 0);
    lv_obj_add_flag(cancel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(cancel, confirm_cancel_cb, LV_EVENT_CLICKED, NULL);
    label_make(cancel, 0, 9, 142, "取消", f_body, HC_INK, false, LV_TEXT_ALIGN_CENTER);

    lv_obj_t *ok = lv_obj_create(box);
    lv_obj_remove_style_all(ok);
    lv_obj_set_pos(ok, 178, 138);
    lv_obj_set_size(ok, 142, 36);
    lv_obj_set_style_bg_color(ok, cc(HC_ORANGE), 0);
    lv_obj_set_style_bg_opa(ok, LV_OPA_COVER, 0);
    lv_obj_add_flag(ok, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(ok, confirm_ok_cb, LV_EVENT_CLICKED, NULL);
    label_make(ok, 0, 9, 142, "确认", f_body, HC_INK, false, LV_TEXT_ALIGN_CENTER);
}

/* 进入安全飞地前先保存播放现场并关闭 DAC；写入 RTC 后重启，由启动分派进入飞地。 */
static void vault_enter_cb(lv_event_t *e)
{
    (void)e;
    if (s_page != PAGE_SETTINGS) {
        return;
    }
    confirm_close();
    player_controller_save_last_position();
    config_store_flush_pending(true);
    player_controller_shutdown_audio_for_switch();
    esp_err_t err = fw_switch_to_inner();
    if (err != ESP_OK) {
        audio_recover_after_failed_shutdown();
        ESP_LOGW(TAG, "request inner world failed: %s", esp_err_to_name(err));
        toast_show("安全飞地 / 时钟不可用");
        settings_refresh_values();
        return;
    }

    /* 重启期间 AMOLED 保持最后一帧：不删旧层，直接盖上整屏引导画面并立即提交。 */
    lv_obj_t *cover = lv_obj_create(lv_scr_act());
    lv_obj_remove_style_all(cover);
    lv_obj_set_pos(cover, 0, 0);
    lv_obj_set_size(cover, HW, HH);
    lv_obj_set_style_bg_color(cover, cc(HC_PAPER), 0);
    lv_obj_set_style_bg_opa(cover, LV_OPA_COVER, 0);
    const lv_font_t *f_body = harmonia_font_cjk();
    const lv_font_t *f_num = harmonia_font_num();
    label_make(cover, 24, 26, 400, "和声 / 系统切换", f_body, HC_INK, false, LV_TEXT_ALIGN_LEFT);
    hline(cover, 0, 52, HW);
    label_make(cover, 24, 92, 412, "03", f_num, HC_ORANGE, false, LV_TEXT_ALIGN_LEFT);
    label_make(cover, 24, 168, 412, "正在进入安全飞地", f_body, HC_INK, false, LV_TEXT_ALIGN_LEFT);
    label_make(cover, 24, 198, 412, "正在保存状态并重启播放器", f_body, HC_MID_GREY, false, LV_TEXT_ALIGN_LEFT);
    deco_rect(cover, 24, 294, 64, 6, HC_ORANGE, false);
    label_make(cover, 24, 322, 412, "播放现场已保存 / 正在重启...", f_body, HC_MID_GREY, false, LV_TEXT_ALIGN_LEFT);
    lv_refr_now(NULL);
    ESP_LOGI(TAG, "switching to inner world, restarting...");
    vTaskDelay(pdMS_TO_TICKS(400));
    esp_restart();
}

static void vault_confirm_open(void)
{
    if (s_confirm != NULL || s_page != PAGE_SETTINGS) {
        return;
    }
    const lv_font_t *f_body = harmonia_font_cjk();
    s_confirm = lv_obj_create(lv_scr_act());
    lv_obj_remove_style_all(s_confirm);
    lv_obj_set_pos(s_confirm, 0, 0);
    lv_obj_set_size(s_confirm, HW, HH);
    lv_obj_set_style_bg_color(s_confirm, cc(HC_INK), 0);
    lv_obj_set_style_bg_opa(s_confirm, LV_OPA_70, 0);
    lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_confirm, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *box = lv_obj_create(s_confirm);
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, 60, 135);
    lv_obj_set_size(box, 340, 190);
    lv_obj_set_style_bg_color(box, cc(HC_PAPER), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, cc(HC_INK), 0);
    lv_obj_set_style_border_width(box, 1, 0);
    lv_obj_add_flag(box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);

    label_make(box, 20, 16, 300, "系统 / 01", f_body, HC_ORANGE, false, LV_TEXT_ALIGN_LEFT);
    label_make(box, 20, 40, 300, "进入安全飞地?", f_body, HC_INK, false, LV_TEXT_ALIGN_LEFT);
    label_make(box, 20, 68, 300,
               "USB 传歌 / USB 声卡\n将保存播放进度并重启\n播放器音频将停止",
               f_body, HC_INK, false, LV_TEXT_ALIGN_LEFT);

    lv_obj_t *cancel = lv_obj_create(box);
    lv_obj_remove_style_all(cancel);
    lv_obj_set_pos(cancel, 20, 138);
    lv_obj_set_size(cancel, 142, 36);
    lv_obj_set_style_bg_opa(cancel, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(cancel, cc(HC_INK), 0);
    lv_obj_set_style_border_width(cancel, 1, 0);
    lv_obj_add_flag(cancel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(cancel, confirm_cancel_cb, LV_EVENT_CLICKED, NULL);
    label_make(cancel, 0, 9, 142, "取消", f_body, HC_INK, false, LV_TEXT_ALIGN_CENTER);

    lv_obj_t *ok = lv_obj_create(box);
    lv_obj_remove_style_all(ok);
    lv_obj_set_pos(ok, 178, 138);
    lv_obj_set_size(ok, 142, 36);
    lv_obj_set_style_bg_color(ok, cc(HC_ORANGE), 0);
    lv_obj_set_style_bg_opa(ok, LV_OPA_COVER, 0);
    lv_obj_add_flag(ok, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(ok, vault_enter_cb, LV_EVENT_CLICKED, NULL);
    label_make(ok, 0, 9, 142, "重启", f_body, HC_INK, false, LV_TEXT_ALIGN_CENTER);
}

static void settings_item_cb(lv_event_t *e)
{
    int which = (int)(intptr_t)lv_event_get_user_data(e);
    if (s_page != PAGE_SETTINGS) {
        return;
    }
    switch (which) {
    case 0:
        vault_confirm_open();
        return;
    case 1:
        cycle_dac_filter();
        break;
    case 2:
        confirm_volume_unlock();
        return;
    case 3:
        toggle_bluetooth();
        break;
    case 4:
        toggle_time_format();
        break;
    case 5:
        toggle_battery_care();
        break;
    case 6:
        toggle_lyrics();
        break;
    case 7:
        cycle_sleep_timer();
        break;
    case 8:
        overlay_close_to_main();
        return;
    default:
        return;
    }
    settings_refresh_values();
}

static void settings_open(void)
{
    overlay_destroy_only();
    s_page = PAGE_SETTINGS;
    make_overlay();
    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);

    const lv_font_t *f_body = harmonia_font_cjk();
    const lv_font_t *f_mono = &font_grid_mono_14;
    const lv_font_t *f_icon16 = &lv_font_montserrat_16;
    label_make(s_overlay, 12, 9, 250, "设置 / 系统功能九宫格", f_body, HC_INK, false, LV_TEXT_ALIGN_LEFT);
    label_make(s_overlay, 330, 9, 118, "09 项功能", f_body, HC_MUTED, false, LV_TEXT_ALIGN_RIGHT);
    hline(s_overlay, 0, 36, HW);
    const int cell_h = 141;
    for (int r = 1; r < 3; ++r) {
        hline(s_overlay, 0, 36 + r * cell_h, HW);
    }
    vline(s_overlay, 153, 36, 424);
    vline(s_overlay, 306, 36, 424);

    static const char *const k_no[9] = {
        "01", "02", "03", "04", "05", "06", "07", "08", "09"
    };
    static const char *const k_name[9] = {
        "安全飞地", "数字滤波", "音量解锁", "蓝牙连接",
        "时间格式", "电池保护", "歌词显示", "睡眠定时", "返回播放"
    };
    static const char *const k_icon[9] = {
        LV_SYMBOL_UPLOAD, LV_SYMBOL_AUDIO, LV_SYMBOL_WARNING, LV_SYMBOL_AUDIO,
        LV_SYMBOL_REFRESH, LV_SYMBOL_BATTERY_FULL, LV_SYMBOL_LIST, LV_SYMBOL_POWER, LV_SYMBOL_LEFT
    };
    for (int i = 0; i < 9; ++i) {
        int col = i % 3;
        int row = i / 3;
        int x = col * 153;
        int y = 36 + row * cell_h;
        int w = (col == 2) ? 154 : 153;
        label_make(s_overlay, x + 12, y + 12, 60, k_no[i], f_mono, HC_ORANGE, false, LV_TEXT_ALIGN_LEFT);
        label_make(s_overlay, x + w - 44, y + 10, 32, k_icon[i], f_icon16, HC_MUTED, false, LV_TEXT_ALIGN_RIGHT);
        label_make(s_overlay, x + 12, y + 64, w - 24, k_name[i], f_body, HC_INK, false, LV_TEXT_ALIGN_LEFT);
        s_set_val[i] = label_make(s_overlay, x + 12, y + 98, w - 24, "---", f_body, HC_MID_GREY, true, LV_TEXT_ALIGN_LEFT);
        hit_area(s_overlay, x, y, w, cell_h, settings_item_cb, (void *)(intptr_t)i);
    }
    settings_refresh_values();
}

/* ------------------------------------------------------------------ */
/* 待机表盘                                                            */
/* ------------------------------------------------------------------ */
static void standby_tap_cb(lv_event_t *e)
{
    (void)e;
    if (s_page == PAGE_STANDBY) {
        overlay_close_to_main();
    }
}

static void standby_update(void)
{
    if (s_page != PAGE_STANDBY || s_overlay == NULL || s_std_time == NULL) {
        return;
    }
    rtc_time_t t;
    bool ok = read_clock(&t);
    bool h24 = config_store_get_time_24h();
    uint32_t sec = (uint32_t)t.second + (uint32_t)t.minute * 60u + (uint32_t)t.hour * 3600u;
    if (ok && sec != s_std_last_sec) {
        s_std_last_sec = sec;
        char buf[32];
        clock_hms(&t, h24, buf, sizeof(buf));
        if (!h24) {
            strncat(buf, t.hour < 12u ? " 上午" : " 下午", sizeof(buf) - strlen(buf) - 1u);
        }
        label_set_if_changed(s_std_time, buf);
        clock_date_text(&t, true, buf, sizeof(buf));
        label_set_if_changed(s_std_date, buf);
        battery_text(buf, sizeof(buf));
        label_set_if_changed(s_std_bat, buf);
        float angle = ((float)t.second * 6.0f - 90.0f) * 0.01745329252f;
        int dx = 230 + (int)(cosf(angle) * 134.0f) - 4;
        int dy = 230 + (int)(sinf(angle) * 134.0f) - 4;
        lv_obj_set_pos(s_std_dot, dx, dy);
    }
}

static void standby_open(void)
{
    overlay_destroy_only();
    s_page = PAGE_STANDBY;
    make_overlay();
    s_std_last_sec = UINT32_MAX;
    /* 根对象可点击：整屏任意位置轻触即回到播放器。 */
    lv_obj_add_event_cb(s_overlay, standby_tap_cb, LV_EVENT_CLICKED, NULL);

    const lv_font_t *f_body = harmonia_font_cjk();
    const lv_font_t *f_num = harmonia_font_num();
    for (int x = 80; x < HW; x += 80) {
        deco_rect(s_overlay, x, 0, 1, HH, HC_SECONDARY, false);
    }
    for (int y = 80; y < HH; y += 80) {
        deco_rect(s_overlay, 0, y, HW, 1, HC_SECONDARY, false);
    }
    label_make(s_overlay, 12, 10, 200, "待机 / 01", f_body, HC_MID_GREY, false, LV_TEXT_ALIGN_LEFT);
    s_std_date = label_make(s_overlay, 238, 10, 210, "----.--.--", f_body, HC_MID_GREY, false, LV_TEXT_ALIGN_RIGHT);
    s_std_bat = label_make(s_overlay, 12, 420, 180, "电量 --%", f_body, HC_MID_GREY, false, LV_TEXT_ALIGN_LEFT);
    label_make(s_overlay, 280, 420, 168, "和声 / 本地", f_body, HC_MID_GREY, false, LV_TEXT_ALIGN_RIGHT);

    deco_rect(s_overlay, 90, 90, 280, 280, HC_INK, true);
    deco_ring(s_overlay, 110, 110, 240, 240, 0x5A5650u);
    label_make(s_overlay, 90, 166, 280, "和声 / 待机", f_body, HC_MUTED, false, LV_TEXT_ALIGN_CENTER);
    s_std_time = label_make(s_overlay, 90, 212, 280, "--:--", f_num, HC_PAPER, false, LV_TEXT_ALIGN_CENTER);
    label_make(s_overlay, 90, 264, 280, "轻触任意处唤醒", f_body, HC_MUTED, false, LV_TEXT_ALIGN_CENTER);
    s_std_dot = deco_rect(s_overlay, 226, 92, 8, 8, HC_ORANGE, true);
    label_make(s_overlay, 0, 440, HW, "顶边下滑控制 / 左缘右滑曲库 / 底边上滑歌词", f_body, HC_MUTED, false, LV_TEXT_ALIGN_CENTER);
    standby_update();
}

/* ------------------------------------------------------------------ */
/* 手势                                                                */
/* ------------------------------------------------------------------ */
static void gesture_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING &&
        code != LV_EVENT_RELEASED && code != LV_EVENT_PRESS_LOST) {
        return;
    }
    lv_indev_t *indev = lv_indev_get_act();
    if (indev == NULL) {
        return;
    }
    if (code == LV_EVENT_PRESSED) {
        s_sheet_armed = false;
        s_sheet_back_hotzone = false;
        if (s_sheet_dragging) {
            return;
        }
        /* 吸附动画期间吞掉整段触摸，防止落点继续触发被移动中的控件。 */
        if (s_sheet_animating) {
            lv_indev_wait_release(indev);
            return;
        }
        if (s_page != PAGE_MAIN && s_page != PAGE_CONTROL &&
            s_page != PAGE_LIBRARY && s_page != PAGE_LYRICS) {
            return;
        }
        lv_point_t pt;
        lv_indev_get_point(indev, &pt);
        sheet_kind_t kind = SHEET_NONE;
        bool from_main = false;
        if (s_page == PAGE_MAIN) {
            from_main = true;
            if (pt.y < 40) {
                kind = SHEET_CONTROL; /* 上缘下滑 → 控制中心 */
            } else if (pt.x < 40) {
                kind = SHEET_LIBRARY; /* 左缘右滑 → 曲库抽屉 */
            } else if (pt.y > 420) {
                kind = SHEET_LYRICS; /* 下缘上滑 → 全屏歌词 */
            }
        } else if (s_page == PAGE_CONTROL) {
            kind = SHEET_CONTROL;
        } else if (s_page == PAGE_LIBRARY) {
            kind = SHEET_LIBRARY;
        } else {
            kind = SHEET_LYRICS;
        }
        if (kind == SHEET_NONE) {
            return;
        }
        /*
         * 曲库只允许从右侧露出的蒙版区起步左滑返回；抽屉内部的横滑、
         * 点按和列表/字母轨拖动都不归根手势处理。
         */
        if (kind == SHEET_LIBRARY && s_page == PAGE_LIBRARY && pt.x < LIB_W) {
            return;
        }
        s_sheet_back_hotzone = !from_main && ((kind == SHEET_CONTROL && pt.y > HH - SHEET_BACK_HOTZONE) ||
                                              (kind == SHEET_LIBRARY && pt.x >= LIB_W) ||
                                              (kind == SHEET_LYRICS && pt.y < SHEET_BACK_HOTZONE));
        s_sheet_armed = true;
        s_sheet_from_main = from_main;
        s_sheet_drag_kind = kind;
        s_sheet_touch_start = pt;
        s_sheet_indev = indev;
        return;
    }

    if (s_sheet_dragging) {
        if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
            /* RELEASED / PRESS_LOST 先到而 33ms 定时器尚未采样时，补上松手前的
               最后一个触点位置，避免跟手进度比手指停下的位置少几像素。 */
            lv_point_t pt;
            lv_indev_get_point(indev, &pt);
            sheet_drag_update(pt.x, pt.y);
            sheet_drag_finish();
        }
        return;
    }
    if (!s_sheet_armed) {
        return;
    }
    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_sheet_armed = false;
        return;
    }
    if (s_sheet_animating) {
        s_sheet_armed = false;
        return;
    }
    if (s_cc_slider_horizontal) {
        /* 横向拖拽已归属音量/亮度滑条，不再与竖向抽屉收回争抢。 */
        s_sheet_armed = false;
        return;
    }
    lv_point_t pt;
    lv_indev_get_point(indev, &pt);
    int dx = pt.x - s_sheet_touch_start.x;
    int dy = pt.y - s_sheet_touch_start.y;
    int adx = abs(dx);
    int ady = abs(dy);
    sheet_kind_t kind = s_sheet_drag_kind;

    if (s_sheet_from_main) {
        if (s_page != PAGE_MAIN) {
            s_sheet_armed = false;
            return;
        }
        bool forward = false;
        if (kind == SHEET_CONTROL) {
            forward = (dy >= SHEET_EDGE_SLOP && dy > adx);
        } else if (kind == SHEET_LIBRARY) {
            forward = (dx >= SHEET_EDGE_SLOP && dx > ady);
        } else if (kind == SHEET_LYRICS) {
            forward = (-dy >= SHEET_EDGE_SLOP && -dy > adx);
        }
        if (!forward) {
            return;
        }

        /* 越过方向阈值才创建页面；创建前保留本次按压的起点与输入设备，
           overlay_destroy_only() 会清空全局手势状态。 */
        lv_point_t start = s_sheet_touch_start;
        lv_indev_t *saved_indev = s_sheet_indev;
        s_sheet_armed = false;
        if (kind == SHEET_CONTROL) {
            control_open();
        } else if (kind == SHEET_LIBRARY) {
            library_open();
        } else if (kind == SHEET_LYRICS) {
            lyrics_open();
        }
        if (s_overlay == NULL) {
            return;
        }
        s_sheet_dragging = true;
        s_sheet_from_main = true;
        s_sheet_back_hotzone = false;
        s_sheet_drag_kind = kind;
        s_sheet_indev = saved_indev;
        s_sheet_touch_start = start;
        lv_indev_wait_release(indev);
        sheet_drag_update(pt.x, pt.y);
        return;
    }

    /* 已展开页面：反向滑动越过阈值后与主屏同一个状态机跟手收回。 */
    if ((kind == SHEET_CONTROL && s_page != PAGE_CONTROL) ||
        (kind == SHEET_LIBRARY && s_page != PAGE_LIBRARY) ||
        (kind == SHEET_LYRICS && s_page != PAGE_LYRICS)) {
        s_sheet_armed = false;
        return;
    }
    int grab_slop = s_sheet_back_hotzone ? SHEET_BACK_HOTZONE_SLOP : SHEET_EDGE_SLOP;
    bool backward = false;
    if (kind == SHEET_CONTROL) {
        backward = (-dy >= grab_slop && -dy > adx);
    } else if (kind == SHEET_LIBRARY) {
        backward = (-dx >= grab_slop && -dx > ady);
    } else if (kind == SHEET_LYRICS) {
        backward = (dy >= grab_slop && dy > adx);
    }
    if (!backward) {
        return;
    }
    s_sheet_armed = false;
    s_sheet_back_hotzone = false;
    s_sheet_dragging = true;
    s_sheet_from_main = false;
    s_sheet_indev = indev;
    lv_indev_wait_release(indev);
    sheet_drag_update(pt.x, pt.y);
}

/* ------------------------------------------------------------------ */
/* 33ms UI 主定时器：输入/时间文字照常，频谱逐帧，底部波形在内部按 220ms 步进。 */
/* ------------------------------------------------------------------ */
static void harmonia_tick(lv_timer_t *timer)
{
    (void)timer;
    uint32_t now = lv_tick_get();
    if (s_toast != NULL && (int32_t)(now - s_toast_until) >= 0) {
        lv_obj_del(s_toast);
        s_toast = NULL;
    }
    /* 接管拖动后 LVGL 不再派发 PRESSING；由 33ms 主定时器持续读取触点位置跟手。 */
    if (s_sheet_dragging && s_sheet_indev != NULL) {
        lv_point_t pt;
        lv_indev_get_point(s_sheet_indev, &pt);
        sheet_drag_update(pt.x, pt.y);
        if (lv_indev_get_state(s_sheet_indev) == LV_INDEV_STATE_RELEASED) {
            sheet_drag_finish();
        }
    }
    if (s_page == PAGE_MAIN) {
        main_update_dynamic(false);
    } else if (s_page == PAGE_CONTROL) {
        cc_refresh_clock(false);
    } else if (s_page == PAGE_LYRICS) {
        lyrics_update();
    } else if (s_page == PAGE_STANDBY) {
        standby_update();
    }
}

/* ------------------------------------------------------------------ */
/* 公共入口                                                            */
/* ------------------------------------------------------------------ */
void main_ui_create(void)
{
    const size_t pixels = (size_t)HW * HH;
    const size_t bytes = pixels * sizeof(uint16_t);
    const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    s_canvas_buf = heap_caps_aligned_alloc(64, bytes, caps);
    s_static_buf = heap_caps_aligned_alloc(64, bytes, caps);
    s_lyr_text_buf = heap_caps_malloc(LYR_TEXT_BUF_CAP, caps);
    if (s_canvas_buf == NULL || s_static_buf == NULL || s_lyr_text_buf == NULL) {
        ESP_LOGE(TAG, "harmonia canvas/text alloc failed (%u B x2 + %u B)",
                 (unsigned)bytes, (unsigned)LYR_TEXT_BUF_CAP);
        if (s_canvas_buf != NULL) {
            heap_caps_free(s_canvas_buf);
            s_canvas_buf = NULL;
        }
        if (s_static_buf != NULL) {
            heap_caps_free(s_static_buf);
            s_static_buf = NULL;
        }
        if (s_lyr_text_buf != NULL) {
            heap_caps_free(s_lyr_text_buf);
            s_lyr_text_buf = NULL;
        }
        return;
    }
    s_page = PAGE_MAIN;
    s_ui_visible = true;
    s_overlay = NULL;
    s_confirm = NULL;
    s_toast = NULL;
    s_toast_until = 0;
    s_status_force = true;
    s_last_status_ms = 0;
    s_last_battery_ms = 0;
    s_spec_init = false;
    s_was_playing = false;
    s_wave_force = true;
    s_last_wave_ms = 0u;
    s_spec_epoch = 0;
    s_sheet_armed = false;
    s_sheet_dragging = false;
    s_sheet_from_main = false;
    s_sheet_back_hotzone = false;
    s_sheet_animating = false;
    s_sheet_anim_closing = false;
    s_sheet_drag_kind = SHEET_NONE;
    s_sheet_anim_kind = SHEET_NONE;
    s_sheet_progress = 0;
    s_sheet_indev = NULL;
    s_cc_slider_active = -1;
    s_cc_slider_horizontal = false;
    s_cc_slider_dirty = false;
    memset(s_spec_cur_q4, 0, sizeof(s_spec_cur_q4));
    memset(s_spec_cap_q4, 0, sizeof(s_spec_cap_q4));
    memset(s_spec_cap_vel_q4, 0, sizeof(s_spec_cap_vel_q4));
    memset(s_spec_target, 0, sizeof(s_spec_target));
    memset(s_spec_last_h, 0xFF, sizeof(s_spec_last_h));
    memset(s_spec_last_cap, 0xFF, sizeof(s_spec_last_cap));

    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, cc(HC_PAPER), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    build_main_screen(scr);
    boot_trace_mark("ui-main-harmonia");

    if (s_tick_timer != NULL) {
        lv_timer_del(s_tick_timer);
    }
    s_tick_timer = lv_timer_create(harmonia_tick, 33, NULL);
    player_controller_get_status(&s_status);
    main_refresh_texts(NULL, false);
}

void main_ui_switch_tab(uint8_t tab)
{
    /* Harmonia 是单屏 + 边缘浮层，不再有旧 tabview；保留 API 供既有调用方兼容。 */
    (void)tab;
}

void main_ui_switch_tab_anim(uint8_t tab)
{
    (void)tab;
}

uint8_t main_ui_get_current_tab(void)
{
    return 0;
}

void main_ui_set_visible(bool visible)
{
    s_ui_visible = visible;
    if (s_main == NULL) {
        return;
    }
    /* 子页不再隐藏 s_main，抽屉滑开时底层播放页要持续可见；只有真正息屏/隐藏 UI 才藏。 */
    if (visible) {
        lv_obj_remove_flag(s_main, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_main, LV_OBJ_FLAG_HIDDEN);
    }
}
