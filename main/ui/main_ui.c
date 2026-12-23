#include "ui/main_ui.h"

#include "core/fonts/system_font.h"
#include "core/hardware/audio/audio.h"
#include "core/hardware/audio/cs43131.h"
#include "core/hardware/audio/harmonia_spectrum.h"
#include "core/hardware/audio/mp3_player.h"
#include "core/hardware/audio/sound_preset.h"
#include "core/hardware/battery.h"
#include "core/hardware/bt/bt_service.h"
#include "core/hardware/display.h"
#include "core/hardware/rtc.h"
#include "core/image/cover_jpeg.h"
#include "core/image/default_cover.h"
#include "core/music/cover_art.h"
#include "core/music/lyrics.h"
#include "core/music/song_meta.h"
#include "core/player/player_controller.h"
#include "core/storage/bt_store.h"
#include "core/storage/config_store.h"
#include "core/storage/playlist.h"
#include "core/storage/song_sort.h"
#include "core/system/fw_switch.h"
#include "core/ui/lvgl_port.h"
#include "core/utils/boot_trace.h"
#include "core/utils/power_service.h"
#include "core/utils/sleep_timer.h"
#include "core/utils/task_psram.h"
#include "ui/app.h"
#include "ui/harmonia_fonts/harmonia_fonts.h"
#include "ui/harmonia_settings.h"
#include "ui/harmonia_toggle.h"
#include "ui/toast.h"
#include "ui/watchface.h"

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
 * 浮层：控制中心 / 曲库抽屉 / 全屏歌词 / 设置九宫格由 main_ui 自建，
 *       使用真实播放器、曲库、歌词、音量、亮度 API；待机表盘由 ui/watchface.c 提供。
 */

#define HW 460
#define HH 460

/* 配色来自 Harmonia 主题模块（暖纸 / 夜墨）；函数在创建对象时取值。 */
#define HC_PAPER       (harmonia_theme_color(0))
#define HC_SECONDARY   (harmonia_theme_color(1))
#define HC_INK         (harmonia_theme_color(2))
#define HC_ORANGE      (harmonia_theme_color(3))
#define HC_MUTED       (harmonia_theme_color(4))
#define HC_MID_GREY    (harmonia_theme_color(5))
#define HC_NEAR_INK    (harmonia_theme_color(6))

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
/*
 * 曲库正文统一使用 24px NPF 全字库。上一版为 20.2px，本轮按要求再放大
 * 10%：24 * 237 / 256 ≈ 22.2px。transform 不参与 LVGL 排版，因此按缩放
 * 反算逻辑宽度，让省略号和滚动判定仍以实际可见宽度为准。
 *
 * 文件夹行仍在右侧保留“>”入口，标题不与箭头相碰；全部曲目行删除了
 * 文件格式列，标题可见宽度从 260px 扩到 304px，直到竖向滚动条左侧。
 */
#define LIB_TITLE_FONT_ZOOM    237
#define LIB_TITLE_VISIBLE_W    260
#define LIB_TITLE_LAYOUT_W     ((LIB_TITLE_VISIBLE_W * 256) / LIB_TITLE_FONT_ZOOM)
#define LIB_SONG_TITLE_VISIBLE_W 304
#define LIB_SONG_TITLE_LAYOUT_W  ((LIB_SONG_TITLE_VISIBLE_W * 256) / LIB_TITLE_FONT_ZOOM)
#define LIB_TITLE_Y            7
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
    PAGE_COVER,
    PAGE_SETTINGS,
} harmonia_page_t;

typedef enum {
    SHEET_NONE = 0,
    SHEET_CONTROL,
    SHEET_LIBRARY,
    SHEET_LYRICS,
    SHEET_COVER,
} sheet_kind_t;

/* ------------------------------------------------------------------ */
/* 主界面 / 定时器共享状态                                             */
/* ------------------------------------------------------------------ */
static lv_obj_t *s_main;
static lv_obj_t *s_canvas;
static lv_timer_t *s_tick_timer;
/* 跟手拖动单独用高频定时器采样；主定时器仍保持 33ms，避免空载时抬高 UI 轮询开销。 */
static lv_timer_t *s_sheet_drag_timer;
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

/* 播放页右侧左滑的全屏封面。图像解码在低优先级 PSRAM 栈任务中完成，
 * LVGL 任务只持有当前显示图和缓存的所有权；关闭抽屉时保留一张已解码封面，
 * 再次打开同一首歌可以直接显示。 */
#define COVER_VIEW_START_MIN_X   300
#define COVER_VIEW_START_MIN_Y   40
#define COVER_VIEW_START_MAX_Y   286
#define COVER_VIEW_PATH_MAX      512
#define COVER_VIEW_TASK_STACK    (8 * 1024)
#define COVER_VIEW_TASK_PRIO     1 /* 低于音频播放任务，后台读卡/解码不抢实时播放 */
#define COVER_VIEW_TASK_CORE     1
static lv_obj_t *s_cover_img;
static lv_image_dsc_t s_cover_dsc;
static bool s_cover_dsc_owned;
static bool s_cover_cache_valid;
static bool s_cover_ui_synced;
static uint32_t s_cover_cache_global;
static char s_cover_cache_path[COVER_VIEW_PATH_MAX];
static TaskHandle_t s_cover_task;
static uint32_t s_cover_req_gen;
static uint32_t s_cover_req_global;
static bool s_cover_pending_valid;
static char s_cover_req_path[COVER_VIEW_PATH_MAX];

/* 控制中心 */
static lv_obj_t *s_cc_time;
static lv_obj_t *s_cc_date;
static lv_obj_t *s_cc_bat;
static lv_obj_t *s_cc_param_val[3];
static lv_obj_t *s_cc_bt_toggle;
static int s_cc_bt_on_shown = -1;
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
/* “文件夹”进入的“全部曲目”只显示所选目录；再次点“全部曲目”恢复全库。 */
static bool s_lib_folder_active;
static uint32_t s_lib_folder_song_start;
static uint32_t s_lib_folder_song_count;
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
/* 手动浏览按约一行（居中行高 + 句间距）为一个刻度；松手后仍会保留拖动余量。 */
#define LYR_MANUAL_STEP 50
#define LYR_MANUAL_SLOP 4
/* 播放中停手后稍候自动回到当前行；暂停时停在浏览位置，恢复播放后才重新计时。 */
#define LYR_RESUME_DELAY_MS 1500u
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
/* 当前窗口的几何中心行（自动跟随或手动浏览），用于安全地判断能否复用窗口做滑动。 */
static int32_t s_lyr_window_center = -1;
static int32_t s_lyr_target_y;
static bool s_lyr_manual_active;
static int32_t s_lyr_manual_start_y;
static int32_t s_lyr_manual_start_idx = -1;
static int32_t s_lyr_manual_view_idx = -1;
static bool s_lyr_touch_tracking;
static bool s_lyr_touch_dragging;
static lv_point_t s_lyr_touch_start;
static uint32_t s_lyr_resume_at_ms;

/* 设置九宫格 */
static lv_obj_t *s_set_val[9];

static void settings_open(void);
static void cover_view_on_destroy(void);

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
    s_cover_img = NULL;
    s_cc_time = NULL;
    s_cc_date = NULL;
    s_cc_bat = NULL;
    s_cc_param_val[0] = s_cc_param_val[1] = s_cc_param_val[2] = NULL;
    s_cc_bt_toggle = NULL;
    s_cc_bt_on_shown = -1;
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
    s_lyr_window_center = -1;
    s_lyr_target_y = 0;
    s_lyr_manual_active = false;
    s_lyr_manual_start_y = 0;
    s_lyr_manual_start_idx = -1;
    s_lyr_manual_view_idx = -1;
    s_lyr_touch_tracking = false;
    s_lyr_touch_dragging = false;
    s_lyr_resume_at_ms = 0;
    for (int i = 0; i < 9; ++i) {
        s_set_val[i] = NULL;
    }
}

static void sheet_anim_exec_cb(void *var, int32_t v);
static void lyrics_scroll_anim_exec(void *var, int32_t v);

static void overlay_destroy_only(void)
{
    if (s_sheet_drag_timer != NULL) {
        lv_timer_pause(s_sheet_drag_timer);
    }
    harmonia_settings_cleanup();
    /* 先让在途封面解码失效并断开图像控件引用，再删覆盖层；已解码的缓存保留，
     * 避免关闭/重新打开时反复解码同一张封面。 */
    cover_view_on_destroy();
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
    case SHEET_COVER:
        x = SHEET_TRAVEL - progress; /* 从右边左滑 */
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
    } else if (s_page == PAGE_COVER) {
        kind = SHEET_COVER;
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
    if (s_sheet_drag_timer != NULL) {
        lv_timer_pause(s_sheet_drag_timer);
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
    case SHEET_COVER:
        progress = s_sheet_from_main ? -dx : (SHEET_TRAVEL - dx);
        break;
    default:
        return;
    }
    sheet_apply_progress(s_sheet_drag_kind, progress);
}

/* 约 125Hz 读取当前触点；跟手绘制仍由 LVGL 的 16ms 刷新节拍合并，不额外刷屏。 */
static void sheet_drag_poll_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_sheet_dragging || s_sheet_indev == NULL) {
        return;
    }
    lv_point_t pt;
    lv_indev_get_point(s_sheet_indev, &pt);
    sheet_drag_update(pt.x, pt.y);
    if (lv_indev_get_state(s_sheet_indev) == LV_INDEV_STATE_RELEASED) {
        sheet_drag_finish();
    }
}

/* 主界面与设置统一走全局 Toast：黑底白字、小圆角，固定两秒后渐隐。 */
static void toast_show(const char *text)
{
    ui_toast_show(text);
}

/* ------------------------------------------------------------------ */
/* 时间 / 输出 / 增益 文案                                             */
/* ------------------------------------------------------------------ */
static const char *filter_short(audio_dac_filter_t filter)
{
    switch (filter) {
    case AUDIO_FILTER_FAST_MIN: return "快/最小相位";
    case AUDIO_FILTER_FAST_LIN: return "快/线性相位";
    case AUDIO_FILTER_SLOW_MIN: return "慢/最小相位";
    case AUDIO_FILTER_SLOW_LIN: return "慢/线性相位";
    case AUDIO_FILTER_NOS:      return "无过采样";
    default:                    return "自定义";
    }
}

/* 控制中心只展示耳机/线路两种听感出口；历史直通档位并入线路显示。 */
static const char *output_short_text(uint8_t profile)
{
    return profile <= 2u ? "耳机" : "线路";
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
 * 主界面电量：只刷新百分比。充电状态等提示不再占用盘面第二行。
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

/* ------------------------------------------------------------------ */
/* 全屏封面：后台异步解码，右滑跟手关闭                                */
/* ------------------------------------------------------------------ */
static void cover_view_task(void *arg)
{
    (void)arg;
    char path[COVER_VIEW_PATH_MAX];

    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        lvgl_port_lock(-1);
        uint32_t gen = s_cover_req_gen;
        uint32_t target = s_cover_req_global;
        snprintf(path, sizeof(path), "%s", s_cover_req_path);
        bool active = s_cover_pending_valid && s_page == PAGE_COVER && s_cover_img != NULL;
        lvgl_port_unlock();
        if (!active || path[0] == '\0') {
            continue;
        }

        /* .npd 内嵌封面优先；缺失时回退音频文件内嵌/同目录封面。读卡和大图
         * 软件解码都在这个低优先级任务里做，不占用 LVGL/音频任务的执行时间。 */
        song_meta_t meta;
        if (song_meta_load(path, &meta) != ESP_OK) {
            song_meta_free(&meta);
        }
        if (meta.jpeg_data == NULL || meta.jpeg_len == 0) {
            uint8_t *art = NULL;
            uint32_t art_len = 0;
            if (cover_art_find(path, &art, &art_len) == ESP_OK) {
                meta.jpeg_data = art;
                meta.jpeg_len = art_len;
            }
        }

        lv_image_dsc_t decoded = {0};
        bool have_cover = false;
        if (meta.jpeg_data != NULL && meta.jpeg_len > 0 &&
            cover_jpeg_decode_fit(meta.jpeg_data, meta.jpeg_len, HW, HH, &decoded) == ESP_OK) {
            have_cover = true;
        }

        /* 快切、关闭封面层或重新打开都会让请求代号变化；旧结果既不显示也不
         * 释放当前屏上的图片。两次校验路径防止同一编号的列表重建后串封面。 */
        const char *now_path = player_controller_get_current_path();
        player_controller_status_t st;
        player_controller_get_status(&st);
        if (st.cur_global != target || now_path == NULL || strcmp(now_path, path) != 0) {
            if (have_cover) {
                cover_jpeg_free(&decoded);
            }
            song_meta_free(&meta);
            continue;
        }

        lvgl_port_lock(-1);
        now_path = player_controller_get_current_path();
        player_controller_get_status(&st);
        bool still_valid = s_cover_pending_valid && gen == s_cover_req_gen &&
                           s_page == PAGE_COVER && s_overlay != NULL && s_cover_img != NULL &&
                           st.cur_global == target && now_path != NULL && strcmp(now_path, path) == 0;
        if (still_valid) {
            lv_image_dsc_t old = s_cover_dsc;
            bool old_owned = s_cover_dsc_owned;
            if (have_cover) {
                s_cover_dsc = decoded;
                s_cover_dsc_owned = true;
                memset(&decoded, 0, sizeof(decoded));
            } else {
                memset(&s_cover_dsc, 0, sizeof(s_cover_dsc));
                s_cover_dsc_owned = false;
            }
            /* 先让控件指向新图/默认图，再释放旧图，避免短暂悬空指针。 */
            lv_img_set_src(s_cover_img, have_cover ? &s_cover_dsc : default_cover_img());
            if (old_owned) {
                cover_jpeg_free(&old);
            }
            s_cover_ui_synced = true;
            s_cover_cache_valid = true;
            s_cover_cache_global = target;
            snprintf(s_cover_cache_path, sizeof(s_cover_cache_path), "%s", path);
            s_cover_pending_valid = false;
        }
        lvgl_port_unlock();

        if (have_cover) {
            cover_jpeg_free(&decoded);
        }
        song_meta_free(&meta);
    }
}

/* 仅在 LVGL 任务里调用：覆盖层被销毁时让在途解码失效，并断开控件引用。
 * 已解码的 PSRAM 图片保留为一张缓存，不随每次关闭释放。 */
static void cover_view_on_destroy(void)
{
    s_cover_req_gen++;
    s_cover_pending_valid = false;
    s_cover_ui_synced = false;
    s_cover_img = NULL;
    s_cover_req_path[0] = '\0';
}

/* 仅在 LVGL 任务里调用：根据当前曲目显示缓存或发起一次新的异步解码。
 * 每 33ms 调用也只会排一次后台任务，不会在每一帧重复 notify。 */
static void cover_view_update(void)
{
    if (s_page != PAGE_COVER || s_overlay == NULL || s_cover_img == NULL) {
        return;
    }
    const char *cur = player_controller_get_current_path();
    player_controller_status_t st;
    player_controller_get_status(&st);
    char wanted[COVER_VIEW_PATH_MAX];
    snprintf(wanted, sizeof(wanted), "%s", cur != NULL ? cur : "");

    if (s_cover_cache_valid && s_cover_cache_global == st.cur_global &&
        strcmp(s_cover_cache_path, wanted) == 0) {
        if (!s_cover_ui_synced) {
            lv_img_set_src(s_cover_img, s_cover_dsc_owned ? &s_cover_dsc : default_cover_img());
            s_cover_ui_synced = true;
        }
        return;
    }

    if (s_cover_pending_valid && s_cover_req_global == st.cur_global &&
        strcmp(s_cover_req_path, wanted) == 0) {
        return; /* 当前歌曲已经在后台读取/解码，继续显示默认图待替换 */
    }

    /* 换歌或首次打开：先显示默认封面，再作废旧缓存/旧请求。 */
    lv_img_set_src(s_cover_img, default_cover_img());
    s_cover_ui_synced = false;
    if (s_cover_dsc_owned) {
        cover_jpeg_free(&s_cover_dsc);
        s_cover_dsc_owned = false;
    }
    s_cover_cache_valid = false;
    s_cover_req_gen++;
    s_cover_pending_valid = false;
    s_cover_req_path[0] = '\0';
    if (wanted[0] == '\0') {
        /* 没有当前曲目就停用缓存；下一次曲目路径出现时会重新走加载分支。 */
        s_cover_cache_valid = true;
        s_cover_cache_global = st.cur_global;
        s_cover_cache_path[0] = '\0';
        s_cover_ui_synced = true;
        return;
    }

    if (s_cover_task == NULL) {
        BaseType_t created = task_create_psram_stack(cover_view_task, "cover_view",
                                                      COVER_VIEW_TASK_STACK, NULL,
                                                      COVER_VIEW_TASK_PRIO, &s_cover_task,
                                                      COVER_VIEW_TASK_CORE);
        if (created != pdPASS) {
            s_cover_task = NULL;
            ESP_LOGW(TAG, "create cover view task failed, fall back to default cover");
            /* 记录为默认图，避免每帧重试创建任务；换歌/重开后再试。 */
            s_cover_cache_valid = true;
            s_cover_cache_global = st.cur_global;
            snprintf(s_cover_cache_path, sizeof(s_cover_cache_path), "%s", wanted);
            s_cover_ui_synced = true;
            return;
        }
    }

    s_cover_req_global = st.cur_global;
    snprintf(s_cover_req_path, sizeof(s_cover_req_path), "%s", wanted);
    s_cover_pending_valid = true;
    xTaskNotifyGive(s_cover_task);
}

static void cover_tap_cb(lv_event_t *e)
{
    (void)e;
    s_sheet_armed = false;
    sheet_close_animated();
}

static void cover_open(void)
{
    overlay_destroy_only();
    s_page = PAGE_COVER;
    make_overlay();
    /* 全屏封面必须是纯黑底：非方形图等比适配后，两侧/上下留黑而不是露旧画面。 */
    lv_obj_set_style_bg_color(s_overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_overlay, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_overlay, gesture_cb, LV_EVENT_ALL, NULL);
    lv_obj_add_event_cb(s_overlay, cover_tap_cb, LV_EVENT_CLICKED, NULL);

    s_cover_img = lv_img_create(s_overlay);
    lv_img_set_src(s_cover_img, default_cover_img());
    lv_image_set_inner_align(s_cover_img, LV_IMAGE_ALIGN_CENTER);
    lv_obj_set_pos(s_cover_img, 0, 0);
    lv_obj_set_size(s_cover_img, HW, HH);
    lv_obj_remove_flag(s_cover_img, LV_OBJ_FLAG_SCROLLABLE);
    s_cover_ui_synced = false;
    cover_view_update();
}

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
    uint8_t next;
    if (p <= 2u) {
        next = 3u;
    } else {
        /* 从线路输出回耳机时恢复上次耳机档位；越界值兜底为 0.5V。 */
        next = config_store_get_hp_gain();
        if (next > 2u) {
            next = 0u;
        }
    }
    audio_set_output_profile(next);
    config_store_set_output_profile(next);
    char msg[48];
    snprintf(msg, sizeof(msg), "输出 / %s", output_short_text(next));
    toast_show(msg);
    s_status_force = true;
}

static void cycle_sleep_timer(void)
{
    static const uint8_t options[] = {0, 15, 30, 45, 60, 120};
    const int option_count = (int)(sizeof(options) / sizeof(options[0]));
    uint32_t cur = sleep_timer_is_active() ? sleep_timer_get_minutes() : 0u;
    int next = 0;
    for (int i = 0; i < option_count; ++i) {
        if ((uint32_t)options[i] == cur) {
            next = (i + 1) % option_count;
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
    audio_dac_filter_t cur = audio_get_dac_filter();
    int next = (unsigned)cur < (unsigned)AUDIO_FILTER_MAX
                   ? ((int)cur + 1) % (int)AUDIO_FILTER_MAX : 0;
    audio_dac_filter_t nf = (audio_dac_filter_t)next;
    if (audio_set_dac_filter(nf) != ESP_OK) {
        toast_show("滤波器切换失败");
        return;
    }
    char msg[64];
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

/* 控制中心三态：0=随机，1=顺序，2=单曲。随机优先于单曲循环标志。 */
static uint8_t cc_play_mode_now(void)
{
    if (config_store_get_shuffle()) {
        return 0u;
    }
    if (config_store_get_loop_mode() == (uint8_t)PLAYER_LOOP_SINGLE) {
        return 2u;
    }
    return 1u;
}

static const char *cc_play_mode_text(uint8_t mode)
{
    switch (mode) {
    case 0: return "随机播放";
    case 2: return "单曲播放";
    default: return "顺序播放";
    }
}

static uint8_t cc_sound_style_now(void)
{
    uint8_t idx = config_store_get_sound_preset();
    return idx < SOUND_PRESET_COUNT ? idx : 0u;
}

static const char *cc_sound_style_text(uint8_t idx)
{
    switch (idx) {
    case 0: return "原声";
    case 1: return "流行";
    case 2: return "古典";
    default: return "原声";
    }
}

static void cc_sleep_short_text(char *buf, size_t size)
{
    if (!sleep_timer_is_active()) {
        snprintf(buf, size, "关");
        return;
    }
    snprintf(buf, size, "%um", (unsigned)sleep_timer_get_minutes());
}

static void cc_cycle_play_mode(void)
{
    uint8_t next = (uint8_t)((cc_play_mode_now() + 1u) % 3u);
    if (next == 0u) {
        /* 随机序列与单曲回绕互斥：先退出单曲，再交给播放器建立随机序列。 */
        player_controller_set_loop_mode(PLAYER_LOOP_ALL);
        player_controller_set_shuffle(true);
        /* 播放器切换是异步命令；同步配置镜像让控制中心立即显示目标状态。 */
        config_store_set_shuffle(true);
    } else {
        player_controller_set_shuffle(false);
        config_store_set_shuffle(false);
        player_controller_set_loop_mode(next == 2u ? PLAYER_LOOP_SINGLE : PLAYER_LOOP_ALL);
    }
    char msg[48];
    snprintf(msg, sizeof(msg), "播放模式 / %s", cc_play_mode_text(next));
    toast_show(msg);
}

static void cc_cycle_sound_style(void)
{
    uint8_t next = (uint8_t)((cc_sound_style_now() + 1u) % SOUND_PRESET_COUNT);
    if (sound_preset_apply(next) != ESP_OK) {
        toast_show("音效切换失败");
        return;
    }
    char msg[48];
    snprintf(msg, sizeof(msg), "音效 / %s", cc_sound_style_text(next));
    toast_show(msg);
}

/* 每 33ms 只更新有变化的状态；蓝牙开关沿用统一的橙底白块/空心墨线样式。 */
static void cc_refresh_status_texts(void)
{
    if (s_page != PAGE_CONTROL || s_cc_param_val[0] == NULL) {
        return;
    }
    bool bt = bt_service_is_enabled();
    const char *bt_text = "已关闭";
    if (bt) {
        const char *name = bt_service_connected_name();
        if (bt_service_is_connected() && name != NULL && name[0] != '\0') {
            bt_text = name;
        } else {
            bt_text = "已打开";
        }
    }
    label_set_if_changed(s_cc_param_val[0], bt_text);
    if (s_cc_bt_on_shown != (int)bt) {
        harmonia_toggle_set_state(s_cc_bt_toggle, bt);
        s_cc_bt_on_shown = (int)bt;
    }
    label_set_if_changed(s_cc_param_val[1], cc_play_mode_text(cc_play_mode_now()));
    label_set_if_changed(s_cc_param_val[2], cc_sound_style_text(cc_sound_style_now()));

    char buf[32];
    cc_sleep_short_text(buf, sizeof(buf));
    label_set_if_changed(s_cc_val[1], buf);
    label_set_if_changed(s_cc_val[2], output_short_text(config_store_get_output_profile()));
}

static void cc_refresh_values(void)
{
    if (s_page != PAGE_CONTROL || s_cc_param_val[0] == NULL) {
        return;
    }
    cc_refresh_status_texts();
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
        cc_cycle_play_mode();
    } else {
        cc_cycle_sound_style();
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
        /* 先收起控制中心，再交给独立的 EVA 锁屏表盘；解锁后回到主播放页。 */
        overlay_close_to_main();
        watchface_request_lock();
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
    const lv_font_t *f_num = harmonia_font_num();

    /*
     * 顶区：左侧大号时间，其下为 24px 中文完整日期（主时间字号的一半），
     * 右侧为略小于时间的电量百分比。缩放会让 label 实际略高于布局高度，
     * 因此日期与分隔线之间留出足够空隙。
     */
    s_cc_time = label_make(s_overlay, 18, 10, 260, "00:00", f_num, HC_INK, false, LV_TEXT_ALIGN_LEFT);
    /* 日期比上方时间小一号（24px），并比上一版再下移几像素，和日期栏上沿留白。 */
    s_cc_date = label_make(s_overlay, 18, 62, 424, "----年--月--日 星期--", f_body, HC_INK, false, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_transform_zoom(s_cc_date, 384, 0);
    lv_obj_set_style_transform_pivot_x(s_cc_date, 0, 0);
    lv_obj_set_style_transform_pivot_y(s_cc_date, 0, 0);
    s_cc_bat = label_make(s_overlay, 322, 8, 128, "--%", &lv_font_montserrat_38,
                          HC_INK, false, LV_TEXT_ALIGN_RIGHT);
    hline(s_overlay, 0, 92, HW);

    /* 3 个快捷格：蓝牙是可开/关的二态项，右上角使用统一滑块；播放模式、音效
     * 是多选状态，只用文字表达当前值，不再放置容易被误认成复选框的方块。 */
    static const char *const k_param_head[3] = {"蓝牙", "播放模式", "音效"};
    const int px[3] = {0, 153, 306};
    const int pw[3] = {153, 153, 154};
    vline(s_overlay, 153, 92, 85);
    vline(s_overlay, 306, 92, 85);
    hline(s_overlay, 0, 176, HW);
    s_cc_bt_toggle = harmonia_toggle_create(s_overlay,
                                            px[0] + pw[0] - HARMONIA_TOGGLE_WIDTH - 17,
                                            101, bt_service_is_enabled());
    for (int i = 0; i < 3; ++i) {
        label_make(s_overlay, px[i] + 10, 99, pw[i] - 20, k_param_head[i], f_body, HC_INK, false, LV_TEXT_ALIGN_LEFT);
        /*
         * 第二行是当前参数值。较上一版（zoom 563，约 35.2px）缩小 15%：
         * 563 * 0.85 ≈ 478，即 16 * 478 / 256 ≈ 29.9px。transform 不参与
         * 排版，所以控件宽度仍按逻辑像素预留：4 个汉字刚好能完整显示，
         * 更长的蓝牙设备名自动横向滚动。
         */
        s_cc_param_val[i] = label_make(s_overlay, px[i] + 10, 126, 64, "---", f_body, HC_INK, false, LV_TEXT_ALIGN_LEFT);
        lv_label_set_long_mode(s_cc_param_val[i], LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_set_style_transform_zoom(s_cc_param_val[i], 478, 0);
        lv_obj_set_style_transform_pivot_x(s_cc_param_val[i], 0, 0);
        lv_obj_set_style_transform_pivot_y(s_cc_param_val[i], 0, 0);
        hit_area(s_overlay, px[i], 92, pw[i], 84, cc_param_cb, (void *)(intptr_t)i);
    }

    /*
     * 底栏压缩 25%（152px → 114px）后，把省下的高度还给音量和亮度：
     * 两行标签、色块和触控区整体下移，仍保持 20 段（宽15、步进21）。
     */
    s_cc_bar_lbl[0] = label_make(s_overlay, 18, 190, 260, "音量 / 50%", f_body, HC_INK, false, LV_TEXT_ALIGN_LEFT);
    s_cc_bar_lbl[1] = label_make(s_overlay, 18, 256, 260, "亮度 / 50%", f_body, HC_INK, false, LV_TEXT_ALIGN_LEFT);
    for (int row = 0; row < 2; ++row) {
        int y = row == 0 ? 212 : 278;
        for (int i = 0; i < 20; ++i) {
            s_cc_seg[row][i] = deco_rect(s_overlay, 18 + i * 21, y, 15, 22, HC_SECONDARY, false);
        }
        lv_obj_t *track = hit_area(s_overlay, 0, y - 14, HW, 52, NULL, NULL);
        cc_slider_events(track, row);
    }
    hline(s_overlay, 0, 346, HW);

    /*
     * 底部 4 个入口：四列等宽 115px，标题统一放大到 32px，位于 114px
     * 区域的纵向中心（y=388，实测字墨约 389..417，中心 403）。
     * 睡眠/输出状态缩小 40%：16 * 307 / 256 ≈ 19.2px，放在标题下方的
     * y=430（字墨约 431..447），与标题留 13px 间距，不再遮住标题。
     * 受点阵字形左右留白影响，居中后的字墨中心会有约 1..2px 偏差；
     * 按实测结果对四列做 1px 级微调，让它们在各自 115px 区域内视觉居中。
     */
    static const int8_t k_tile_nudge_x[4] = { 1, 0, 2, 1 };
    static const char *const k_tile_name[4] = {"设置", "睡眠", "输出", "时钟"};
    for (int i = 0; i < 4; ++i) {
        int x = i * 115;
        if (i > 0) {
            vline(s_overlay, x, 346, 114);
        }
        lv_obj_t *title = label_make(s_overlay, x + k_tile_nudge_x[i], 388, 115, k_tile_name[i], f_body, HC_INK, false, LV_TEXT_ALIGN_CENTER);
        lv_obj_set_style_transform_zoom(title, 512, 0);
        lv_obj_set_style_transform_pivot_x(title, 57, 0);
        lv_obj_set_style_transform_pivot_y(title, 0, 0);
        if (i == 1 || i == 2) {
            s_cc_val[i] = label_make(s_overlay, x, 430, 115, "---", f_body, HC_INK, false, LV_TEXT_ALIGN_CENTER);
            lv_obj_set_style_transform_zoom(s_cc_val[i], 307, 0);
            lv_obj_set_style_transform_pivot_x(s_cc_val[i], 57, 0);
            lv_obj_set_style_transform_pivot_y(s_cc_val[i], 0, 0);
        }
        hit_area(s_overlay, x, 346, 115, 114, cc_tile_cb, (void *)(intptr_t)i);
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
    if (s_lib_folder_active) {
        /* 目录起点来自本次打开的播放列表；夹紧一次，防止曲库刷新瞬间越界。 */
        *start = s_lib_folder_song_start < songs ? s_lib_folder_song_start : songs;
        uint32_t left = songs - *start;
        *count = s_lib_folder_song_count < left ? s_lib_folder_song_count : left;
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
            /* 全部曲目不再显示右侧格式列，把宽度让给歌曲名。 */
            tag[0] = '\0';
        }
        /*
         * 选中行允许横向循环滚动长歌名，其余行固定单行省略。
         * 只在模式切换时调用 set_long_mode，避免每次滚动刷新都把动画重置。
         */
        lv_label_long_mode_t title_mode = selected ? LV_LABEL_LONG_SCROLL_CIRCULAR : LV_LABEL_LONG_DOT;
        if (lv_label_get_long_mode(s_lib_row_title[slot]) != title_mode) {
            lv_label_set_long_mode(s_lib_row_title[slot], title_mode);
        }
        int32_t title_layout_w = (s_lib_tab_idx == 0) ? LIB_TITLE_LAYOUT_W : LIB_SONG_TITLE_LAYOUT_W;
        if (lv_obj_get_width(s_lib_row_title[slot]) != title_layout_w) {
            lv_obj_set_width(s_lib_row_title[slot], title_layout_w);
        }
        if (s_lib_tab_idx == 0) {
            lv_obj_remove_flag(s_lib_row_tag[slot], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_lib_row_tag[slot], LV_OBJ_FLAG_HIDDEN);
        }
        label_set_if_changed(s_lib_row_num[slot], num);
        label_set_if_changed(s_lib_row_title[slot], title);
        label_set_if_changed(s_lib_row_tag[slot], tag);
        lv_obj_set_style_bg_color(row, cc(selected ? HC_INK : HC_PAPER), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_text_color(s_lib_row_title[slot], cc(selected ? HC_PAPER : HC_INK), 0);
        lv_obj_set_style_text_color(s_lib_row_num[slot], cc(selected ? HC_ORANGE : HC_MUTED), 0);
        if (s_lib_tab_idx == 0) {
            lv_obj_set_style_text_color(s_lib_row_tag[slot], cc(HC_MUTED), 0);
        }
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
        uint32_t start = 0;
        uint32_t count = 0;
        const playlist_dir_entry_t *de = playlist_dir_at(s_lib_row_idx[slot]);
        if (de != NULL) {
            start = de->song_start;
            count = de->song_count;
        }
        s_lib_folder_active = (de != NULL);
        s_lib_folder_song_start = start;
        s_lib_folder_song_count = count;
        s_lib_tab_idx = 1;
        lib_tab_style();
        /* 新视图从目录内第一首开始；行号与播放索引仍是全库 gi，方便定位。 */
        lib_refresh_rows(true);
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
    /* 点击页签视为显式切换范围：特别是按“全部曲目”可退出目录筛选。 */
    s_lib_folder_active = false;
    s_lib_folder_song_count = 0;
    lib_tab_style();
    lib_refresh_rows(true);
}

static void library_open(void)
{
    overlay_destroy_only();
    s_page = PAGE_LIBRARY;
    /* 默认直接看全库；文件夹页签仍可切换并按名称查看目录。 */
    s_lib_tab_idx = 1;
    s_lib_folder_active = false;
    s_lib_folder_song_count = 0;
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
    const lv_font_t *f_title = harmonia_font_content();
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
        /* 歌曲名/目录名统一 NPF 24px，本轮视觉字号约 22.2px；逻辑宽度
         * 随页签切换：文件夹行保留右侧箭头，歌曲行扩展到滚动条左侧。 */
        s_lib_row_title[slot] = label_make(row, 36, LIB_TITLE_Y, LIB_SONG_TITLE_LAYOUT_W, "",
                                            f_title, HC_INK, true, LV_TEXT_ALIGN_LEFT);
        /* 省略号模式必须先固定单行高度；自动高度永远不会判定为纵向溢出，
         * LVGL 会把文字换成两行后把末尾省略号裁掉。 */
        lv_obj_set_height(s_lib_row_title[slot], lv_font_get_line_height(f_title));
        lv_obj_set_style_transform_pivot_x(s_lib_row_title[slot], 0, 0);
        lv_obj_set_style_transform_pivot_y(s_lib_row_title[slot], 0, 0);
        lv_obj_set_style_transform_zoom(s_lib_row_title[slot], LIB_TITLE_FONT_ZOOM, 0);
        lv_obj_set_style_anim_duration(s_lib_row_title[slot], 5200, 0);
        /* 该标签在文件夹页仅显示“>”入口；在全部曲目页会隐藏，不显示格式。 */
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
    s_lyr_window_center = -1;
    s_lyr_manual_active = false;
    s_lyr_touch_tracking = false;
    s_lyr_touch_dragging = false;
    s_lyr_resume_at_ms = 0;
}

/*
 * 窗口内放 11 条歌词；每条按自身文本换行后的真实高度顺序排版，再令当前
 * 歌词块的中心对齐屏幕中心。切到相邻歌词时仍以 320ms ease-out 滑动；
 * 快速跳转/换歌直接定位，避免跨越多行时的长距离拖尾。
 *
 * 注意：各行统一使用 24px NPF 全字库，按视觉字号用 transform_zoom 缩放。
 * 缩放不参与 LVGL 排版，所以逻辑宽度要按缩放比例反算，行距也要把缩放后的
 * 视觉高度计入，不能只累加排版高度，否则放大后的相邻行会重叠。换行高度
 * 必须等布局刷新后再读。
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
            uint16_t zoom = 225;
            if (d == 0) {
                /* 统一改用 24px NPF 全字库，换算后仍是原来的视觉字号：
                 * 30.75 / 24 / 22.5 / 21.1px（相对于 24px 的 zoom 328/256/240/225）。 */
                color = HC_INK;
                zoom = 328;
            } else if (d == 1) {
                color = 0x5E5D58u;
                zoom = 256;
            } else if (d == 2) {
                color = 0x8C8982u;
                zoom = 240;
            }
            row_zoom[j] = zoom;
            /* 缩放不参与排版：按 zoom 反算逻辑宽度，使各行放大后的可见宽度
             * 都等于视口宽，字号变化不会带来不同的最大行宽。 */
            int32_t label_w = (LYR_VIEW_W - 8) * 256 / (int32_t)zoom;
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
    s_lyr_target_y = target_y;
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
    int32_t old_center = s_lyr_window_center;
    bool can_slide = animate && old_first >= 0 && old_count > 0 &&
                     old_center >= 0 && cur >= old_first && cur < old_first + old_count &&
                     cur != old_center;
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
    s_lyr_window_center = cur;
}

/*
 * 手动歌词滚动只复用现有 11 行窗口：每拖过约一行高度就把“视觉中心”换到下一条，
 * 再叠加不足一行的余量。这样不需要为整首歌词常驻成百上千个 LVGL 标签，既能
 * 一直滑到首尾，也保持音频任务和 UI 绘制的内存预算不变。
 */
static void lyrics_manual_begin(void)
{
    s_lyr_touch_dragging = false;
    if (s_page != PAGE_LYRICS || s_overlay == NULL || s_lyr_scroll == NULL ||
        s_lyr_window_start < 0 || s_lyr_window_count == 0u || s_lyr_window_center < 0) {
        return;
    }
    uint32_t gen = lyrics_view_lock();
    const lyrics_t *lyr = lyrics_get_current();
    if (lyr == NULL || lyr->count == 0u || gen != s_lyr_last_gen) {
        lyrics_view_unlock();
        return;
    }
    int32_t center = s_lyr_window_center;
    if (center < 0) {
        center = 0;
    } else if ((uint32_t)center >= lyr->count) {
        center = (int32_t)lyr->count - 1;
    }
    s_lyr_manual_active = true;
    s_lyr_manual_start_idx = center;
    s_lyr_manual_view_idx = center;
    s_lyr_manual_start_y = s_lyr_touch_start.y;
    s_lyr_resume_at_ms = 0;
    s_lyr_touch_dragging = true;
    lv_anim_delete(s_lyr_scroll, lyrics_scroll_anim_exec);
    lyrics_view_unlock();
}

static void lyrics_manual_drag_update(int32_t y)
{
    if (!s_lyr_manual_active || !s_lyr_touch_dragging || s_lyr_scroll == NULL) {
        return;
    }
    uint32_t gen = lyrics_view_lock();
    const lyrics_t *lyr = lyrics_get_current();
    if (lyr == NULL || lyr->count == 0u || gen != s_lyr_last_gen) {
        lyrics_view_unlock();
        return;
    }
    int32_t count = (int32_t)lyr->count;
    int32_t delta = y - s_lyr_manual_start_y;
    int32_t steps = delta / LYR_MANUAL_STEP;
    int32_t raw_target = s_lyr_manual_start_idx + steps;
    int32_t target = raw_target;
    if (target < 0) {
        target = 0;
    } else if (target >= count) {
        target = count - 1;
    }
    int32_t used_steps = target - s_lyr_manual_start_idx;
    int32_t residual = delta - used_steps * LYR_MANUAL_STEP;
    if (raw_target != target) {
        /* 到顶/到底后只保留少量回弹余量，继续拖动不会把整块歌词拉出视口。 */
        if (residual < -30) {
            residual = -30;
        } else if (residual > 30) {
            residual = 30;
        }
    }
    if (target != s_lyr_manual_view_idx) {
        lyrics_render_window(lyr, target, false);
        s_lyr_manual_view_idx = target;
    }
    lv_obj_set_y(s_lyr_scroll, s_lyr_target_y + residual);
    lyrics_view_unlock();
}

static void lyrics_manual_touch_end(void)
{
    bool was_dragging = s_lyr_touch_dragging;
    s_lyr_touch_tracking = false;
    s_lyr_touch_dragging = false;
    if (!was_dragging || !s_lyr_manual_active) {
        return;
    }
    /* 播放中从松手开始计时；暂停/停止时保持 0，直到重新播放才启动自动归位。 */
    s_lyr_resume_at_ms = (mp3_player_get_state() == MP3_STATE_PLAYING)
                             ? lv_tick_get() + LYR_RESUME_DELAY_MS
                             : 0u;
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
        bool force_follow = false;
        if (s_lyr_manual_active) {
            if (gen != s_lyr_last_gen || state != (lyrics_state_t)s_lyr_last_state) {
                /* 换歌或歌词状态变化时，旧的手动浏览位置没有意义，立即回到新歌词。 */
                s_lyr_manual_active = false;
                s_lyr_resume_at_ms = 0;
            } else {
                /* 手动查看时仍记录真实播放行；播放推进不应该把视图抢回去。 */
                s_lyr_last_idx = cur;
                if (mp3_player_get_state() == MP3_STATE_PLAYING && !s_lyr_touch_dragging) {
                    uint32_t now = lv_tick_get();
                    if (s_lyr_resume_at_ms == 0u) {
                        s_lyr_resume_at_ms = now + LYR_RESUME_DELAY_MS;
                    } else if ((int32_t)(now - s_lyr_resume_at_ms) >= 0) {
                        s_lyr_manual_active = false;
                        s_lyr_resume_at_ms = 0;
                        force_follow = true;
                    }
                } else {
                    /* 手指仍按在屏幕上，或已暂停：不启动自动恢复计时。 */
                    s_lyr_resume_at_ms = 0;
                }
            }
        }
        if (!s_lyr_manual_active &&
            (gen != s_lyr_last_gen || cur != s_lyr_last_idx ||
             s_lyr_last_state != (int32_t)state || force_follow)) {
            bool same_song = (gen == s_lyr_last_gen && s_lyr_last_state == (int32_t)state);
            int32_t show_cur = cur < 0 ? 0 : cur;
            if ((uint32_t)show_cur >= lyr->count) {
                show_cur = (int32_t)lyr->count - 1;
            }
            lyrics_render_window(lyr, show_cur, same_song || force_follow);
            s_lyr_last_gen = gen;
            s_lyr_last_idx = cur;
            s_lyr_last_state = (int32_t)state;
        }
    } else if (gen != s_lyr_last_gen || s_lyr_last_state != (int32_t)state || s_lyr_last_idx != -1) {
        s_lyr_manual_active = false;
        s_lyr_resume_at_ms = 0;
        s_lyr_touch_tracking = false;
        s_lyr_touch_dragging = false;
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
    s_lyr_window_center = -1;
    s_lyr_manual_active = false;
    s_lyr_touch_tracking = false;
    s_lyr_touch_dragging = false;
    s_lyr_resume_at_ms = 0;
    make_overlay();
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_overlay, gesture_cb, LV_EVENT_ALL, NULL);

    const lv_font_t *f_body = harmonia_font_cjk();
    const lv_font_t *f_content = harmonia_font_content();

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
        lv_obj_t *lbl = label_make(s_lyr_scroll, 4, 0, LYR_VIEW_W - 8, "", f_content,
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
    snprintf(buf, sizeof(buf), "滤波 %s", filter_short(audio_get_dac_filter()));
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
    if (s_overlay == NULL) {
        return;
    }
    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);
    harmonia_settings_open(s_overlay, overlay_close_to_main);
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
        s_lyr_touch_tracking = false;
        s_lyr_touch_dragging = false;
        if (s_sheet_dragging) {
            return;
        }
        /* 吸附动画期间吞掉整段触摸，防止落点继续触发被移动中的控件。 */
        if (s_sheet_animating) {
            lv_indev_wait_release(indev);
            return;
        }
        if (s_page != PAGE_MAIN && s_page != PAGE_CONTROL &&
            s_page != PAGE_LIBRARY && s_page != PAGE_LYRICS && s_page != PAGE_COVER) {
            return;
        }
        lv_point_t pt;
        lv_indev_get_point(indev, &pt);
        /* 歌词页只有最上方窄条保留“下滑收回”；其余区域从按下起就交给手动浏览，
         * 免得往下看前一句时误把整个歌词抽屉拉走。 */
        if (s_page == PAGE_LYRICS && pt.y >= SHEET_BACK_HOTZONE &&
            s_lyr_window_start >= 0 && s_lyr_window_count > 0u) {
            s_lyr_touch_tracking = true;
            s_lyr_touch_start = pt;
            return;
        }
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
            } else if (pt.x >= COVER_VIEW_START_MIN_X && pt.y >= COVER_VIEW_START_MIN_Y &&
                       pt.y <= COVER_VIEW_START_MAX_Y) {
                /* 右侧频谱区左滑 → 当前歌曲全屏封面；避开顶部下拉、左侧曲库、
                 * 底部歌词以及波形/进度触控区，横向滑走不会误触播放控制。 */
                kind = SHEET_COVER;
            }
        } else if (s_page == PAGE_CONTROL) {
            kind = SHEET_CONTROL;
        } else if (s_page == PAGE_LIBRARY) {
            kind = SHEET_LIBRARY;
        } else if (s_page == PAGE_LYRICS) {
            kind = SHEET_LYRICS;
        } else if (s_page == PAGE_COVER) {
            kind = SHEET_COVER;
        } else {
            return;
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

    /* 歌词手动浏览：PRESSING 连续跟手；松手只停计时器，不立即改变浏览位置。 */
    if (s_lyr_touch_tracking) {
        lv_point_t pt;
        lv_indev_get_point(indev, &pt);
        if (code == LV_EVENT_PRESSING) {
            if (!s_lyr_touch_dragging) {
                int dx = pt.x - s_lyr_touch_start.x;
                int dy = pt.y - s_lyr_touch_start.y;
                if (abs(dy) >= LYR_MANUAL_SLOP && abs(dy) > abs(dx)) {
                    lyrics_manual_begin();
                }
            }
            if (s_lyr_touch_dragging) {
                lyrics_manual_drag_update(pt.y);
            }
        } else {
            lyrics_manual_touch_end();
        }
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

    /* 顶部热区原本负责下滑收回；若用户从那里向上推，则改判为浏览下一页歌词。 */
    if (!s_sheet_from_main && s_page == PAGE_LYRICS && s_sheet_armed &&
        s_lyr_window_start >= 0 && dy < 0 && -dy >= LYR_MANUAL_SLOP && -dy > adx) {
        s_sheet_armed = false;
        s_sheet_back_hotzone = false;
        s_lyr_touch_start = s_sheet_touch_start;
        s_lyr_touch_tracking = true;
        lyrics_manual_begin();
        if (s_lyr_touch_dragging) {
            lyrics_manual_drag_update(pt.y);
        }
        return;
    }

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
        } else if (kind == SHEET_COVER) {
            forward = (-dx >= SHEET_EDGE_SLOP && -dx > ady);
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
        } else if (kind == SHEET_COVER) {
            cover_open();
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
        if (s_sheet_drag_timer != NULL) {
            lv_timer_resume(s_sheet_drag_timer);
        }
        lv_indev_wait_release(indev);
        sheet_drag_update(pt.x, pt.y);
        return;
    }

    /* 已展开页面：反向滑动越过阈值后与主屏同一个状态机跟手收回。 */
    if ((kind == SHEET_CONTROL && s_page != PAGE_CONTROL) ||
        (kind == SHEET_LIBRARY && s_page != PAGE_LIBRARY) ||
        (kind == SHEET_LYRICS && s_page != PAGE_LYRICS) ||
        (kind == SHEET_COVER && s_page != PAGE_COVER)) {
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
    } else if (kind == SHEET_COVER) {
        backward = (dx >= grab_slop && dx > ady);
    }
    if (!backward) {
        return;
    }
    s_sheet_armed = false;
    s_sheet_back_hotzone = false;
    s_sheet_dragging = true;
    s_sheet_from_main = false;
    s_sheet_indev = indev;
    if (s_sheet_drag_timer != NULL) {
        lv_timer_resume(s_sheet_drag_timer);
    }
    lv_indev_wait_release(indev);
    sheet_drag_update(pt.x, pt.y);
}

/* ------------------------------------------------------------------ */
/* 33ms UI 主定时器：输入/时间文字照常，频谱逐帧，底部波形在内部按 220ms 步进。 */
/* ------------------------------------------------------------------ */
static void harmonia_tick(lv_timer_t *timer)
{
    (void)timer;
    /* 接管拖动后 LVGL 不再派发 PRESSING；由 8ms 跟手定时器读取触点位置。 */
    if (s_page == PAGE_MAIN) {
        main_update_dynamic(false);
    } else if (s_page == PAGE_CONTROL) {
        cc_refresh_status_texts();
        cc_refresh_clock(false);
    } else if (s_page == PAGE_LYRICS) {
        lyrics_update();
    } else if (s_page == PAGE_COVER) {
        cover_view_update();
    } else if (s_page == PAGE_SETTINGS) {
        harmonia_settings_tick();
    }
}

/* ------------------------------------------------------------------ */
/* 公共入口                                                            */
/* ------------------------------------------------------------------ */
void main_ui_create(void)
{
    harmonia_theme_reload();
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
    if (s_sheet_drag_timer != NULL) {
        lv_timer_del(s_sheet_drag_timer);
    }
    s_tick_timer = lv_timer_create(harmonia_tick, 33, NULL);
    s_sheet_drag_timer = lv_timer_create(sheet_drag_poll_cb, 8, NULL);
    lv_timer_pause(s_sheet_drag_timer);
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
