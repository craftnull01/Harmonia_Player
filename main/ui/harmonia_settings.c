// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

/*
 * Harmonia 系统设置（交互域）
 *
 * 视觉沿用 Harmonia Grid 4.0：暖纸、墨黑 1px 网格、信号橙只标“开/当前值”。
 * 九宫格保持 3×3 固定位置，第 7 格留空；各子页由同一套轻量 LVGL 对象构建，
 * 不加载旧版设置菜单。所有状态切换直接调用真实的音频/播放器/蓝牙/显示 API。
 *
 * 注释：这里只做 LVGL 任务内的界面操作；NVS 落盘仍由 config_store 管理。
 */

#include "ui/harmonia_settings.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>

#include "core/fonts/system_font.h"
#include "core/hardware/audio/audio.h"
#include "core/hardware/audio/cs43131.h"
#include "core/hardware/audio/sound_preset.h"
#include "core/hardware/battery.h"
#include "core/hardware/bt/bt_service.h"
#include "core/player/player_controller.h"
#include "core/storage/bt_store.h"
#include "core/storage/config_store.h"
#include "core/system/fw_switch.h"
#include "core/ui/lvgl_port.h"
#include "core/utils/power_service.h"
#include "core/utils/sleep_timer.h"
#include "ui/harmonia_fonts/harmonia_fonts.h"
#include "ui/toast.h"
#include "ui/watchface.h"

#include "esp_app_desc.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_vfs_fat.h"
#include "lvgl.h"

static const char *TAG = "harmonia_settings";

#define HS_W 460
#define HS_H 460
#define HS_COL_X 16
#define HS_RIGHT_X 444

typedef enum {
    HS_PAGE_ROOT = 0,
    HS_PAGE_PLAYBACK,
    HS_PAGE_AUDIO,
    HS_PAGE_BLUETOOTH,
    HS_PAGE_DISPLAY,
    HS_PAGE_POWER,
    HS_PAGE_THEME,
    HS_PAGE_ENCLAVE,
    HS_PAGE_ABOUT,
} hs_page_t;

typedef enum {
    HS_MODAL_NONE = 0,
    HS_MODAL_OUTPUT_DIRECT,
    HS_MODAL_UNLOCK_ON,
    HS_MODAL_ENCLAVE,
    HS_MODAL_BT_LIST,
    HS_MODAL_THEME_LIST,
    HS_MODAL_CLOCK_LIST,
} hs_modal_t;

typedef struct {
    uint32_t paper;
    uint32_t secondary;
    uint32_t ink;
    uint32_t orange;
    uint32_t muted;
    uint32_t mid_grey;
    uint32_t near_ink;
} hs_palette_t;

/* 主题目前提供两套同结构的纸张配色；具体控件都由 s_pal 驱动，切换后重建当前页。 */
static const hs_palette_t k_palettes[] = {
    { 0xEDEBE7u, 0xDCD8D0u, 0x131211u, 0xF04E1Fu, 0xB5B1AAu, 0x77736Du, 0x4A4844u }, /* 暖纸 */
    { 0x171614u, 0x292725u, 0xEDEBE7u, 0xF04E1Fu, 0x8C877Fu, 0xB5B1AAu, 0xC8C2B8u }, /* 夜墨 */
};
static const char *const k_theme_names[] = { "暖纸", "夜墨" };
#define HS_THEME_COUNT ((int)(sizeof(k_theme_names) / sizeof(k_theme_names[0])))
static const char *const k_clock_names[] = { "标准作战", "初号机觉醒" };
#define HS_CLOCK_COUNT ((int)(sizeof(k_clock_names) / sizeof(k_clock_names[0])))

static hs_palette_t s_pal;
static uint8_t s_theme_idx = 0;
static bool s_theme_restart_pending = false;
static uint32_t s_theme_restart_at = 0;
static bool s_det_random = true;
/* 解除限制会按安全流程把当前音量清零；同一次开机内记住解锁前的档位，关闭时恢复。 */
static uint8_t s_unlock_prev_volume = CONFIG_STORE_VOLUME_DEFAULT;

static lv_obj_t *s_parent = NULL;
static lv_obj_t *s_modal = NULL;
static void (*s_on_close)(void) = NULL;
static hs_page_t s_page = HS_PAGE_ROOT;
static hs_modal_t s_modal_kind = HS_MODAL_NONE;

/* 主定时器只更新两个需要异步/周期读硬件的页面，避免销毁正在使用的对象。 */
static lv_obj_t *s_bt_state_text = NULL;
static lv_obj_t *s_bt_state_dot = NULL;
static int s_bt_shown_on = -1;
static lv_obj_t *s_power_charge_text = NULL;
static lv_obj_t *s_power_voltage_text = NULL;
static uint32_t s_power_last_ms = 0;

enum {
    ACT_MODAL_CANCEL = 1,
    ACT_MODAL_CONFIRM,
    ACT_ROOT_BACK,
    ACT_BACK_TO_ROOT,
    ACT_OPEN_PLAYBACK = 10,
    ACT_OPEN_AUDIO,
    ACT_OPEN_BLUETOOTH,
    ACT_OPEN_DISPLAY,
    ACT_OPEN_POWER,
    ACT_OPEN_THEME,
    ACT_OPEN_ENCLAVE,
    ACT_OPEN_ABOUT,
    ACT_PLAY_LOOP = 30,
    ACT_PLAY_MODE,
    ACT_PLAY_DET_RANDOM,
    ACT_PLAY_SLEEP,
    ACT_AUDIO_OUTPUT,
    ACT_AUDIO_GAIN,
    ACT_AUDIO_SOUND,
    ACT_AUDIO_FILTER,
    ACT_AUDIO_UNLOCK,
    ACT_BT_TOGGLE,
    ACT_BT_LIST,
    ACT_DISPLAY_OFF,
    ACT_DISPLAY_LYRIC_OFF,
    ACT_DISPLAY_ROTATE,
    ACT_POWER_CARE,
    ACT_THEME_SELECT,
    ACT_CLOCK_SELECT,
    ACT_ENCLAVE_ENTER,
    ACT_BT_DEVICE = 160,
    ACT_THEME_ITEM = 200,
    ACT_CLOCK_ITEM = 220,
};

static inline lv_color_t hs_col(uint32_t rgb)
{
    return lv_color_hex(rgb);
}

static void hs_palette_apply(void)
{
    s_pal = k_palettes[s_theme_idx < HS_THEME_COUNT ? s_theme_idx : 0u];
}

uint32_t harmonia_theme_color(uint8_t role)
{
    switch (role) {
    case 0: return s_pal.paper;
    case 1: return s_pal.secondary;
    case 2: return s_pal.ink;
    case 3: return s_pal.orange;
    case 4: return s_pal.muted;
    case 5: return s_pal.mid_grey;
    case 6: return s_pal.near_ink;
    default: return s_pal.ink;
    }
}

void harmonia_theme_reload(void)
{
    s_theme_idx = config_store_get_ui_theme();
    if (s_theme_idx >= HS_THEME_COUNT) {
        s_theme_idx = 0;
    }
    hs_palette_apply();
}

static void hs_rect(lv_obj_t *p, int x, int y, int w, int h, uint32_t color)
{
    lv_obj_t *o = lv_obj_create(p);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, hs_col(color), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
}

static lv_obj_t *hs_label(lv_obj_t *p, int x, int y, int w,
                          const char *text, const lv_font_t *font,
                          uint32_t color, lv_text_align_t align)
{
    lv_obj_t *o = lv_label_create(p);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_width(o, w);
    lv_obj_set_height(o, LV_SIZE_CONTENT);
    lv_obj_set_style_text_font(o, font, 0);
    lv_obj_set_style_text_color(o, hs_col(color), 0);
    lv_obj_set_style_text_align(o, align, 0);
    /* 16px 点阵字本身行高约 18px；留 1px 行距，避免多行说明上下粘连。 */
    lv_obj_set_style_text_line_space(o, 1, 0);
    lv_label_set_long_mode(o, LV_LABEL_LONG_WRAP);
    lv_label_set_text(o, text != NULL ? text : "");
    return o;
}

static lv_obj_t *hs_hit(lv_obj_t *p, int x, int y, int w, int h,
                        int action, void *extra)
{
    lv_obj_t *o = lv_obj_create(p);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, hs_col(s_pal.ink), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_user_data(o, extra != NULL ? extra : (void *)(intptr_t)action);
    return o;
}

/* 事件回调统一向前声明。 */
static void hs_action_cb(lv_event_t *e);

static lv_obj_t *hs_clickable_rect(lv_obj_t *parent, int x, int y, int w, int h,
                                   int action, void *extra)
{
    lv_obj_t *o = hs_hit(parent, x, y, w, h, action, extra);
    lv_obj_add_event_cb(o, hs_action_cb, LV_EVENT_CLICKED, NULL);
    return o;
}

static void hs_page_enter(hs_page_t page);
static void hs_rebuild(void);

/* ------------------------------------------------------------------------- */
/* 顶栏 / 弹窗                                                                */
/* ------------------------------------------------------------------------- */

static void hs_header(const char *cn, const char *en)
{
    lv_obj_t *t = hs_label(s_parent, HS_COL_X, 10, 330, cn,
                           harmonia_font_cjk(), s_pal.ink, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_transform_zoom(t, 320, 0);
    lv_obj_set_style_transform_pivot_x(t, 0, 0);
    lv_obj_set_style_transform_pivot_y(t, 0, 0);
    hs_label(s_parent, HS_COL_X + 1, 42, 320, en, &lv_font_montserrat_14,
             s_pal.muted, LV_TEXT_ALIGN_LEFT);

    lv_obj_t *back = hs_clickable_rect(s_parent, 400, 12, 46, 46, ACT_BACK_TO_ROOT, NULL);
    lv_obj_set_style_bg_color(back, hs_col(s_pal.paper), 0);
    lv_obj_set_style_bg_opa(back, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(back, hs_col(s_pal.ink), 0);
    lv_obj_set_style_border_width(back, 2, 0);
    lv_obj_set_style_border_opa(back, LV_OPA_COVER, 0);
    lv_obj_t *bl = lv_label_create(back);
    lv_obj_remove_style_all(bl);
    lv_obj_set_size(bl, 46, 30);
    lv_obj_set_pos(bl, 0, 7);
    lv_obj_set_style_text_font(bl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(bl, hs_col(s_pal.ink), 0);
    lv_obj_set_style_text_align(bl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(bl, "<");

    hs_rect(s_parent, 0, 78, HS_W, 2, s_pal.ink);
}

static void hs_modal_close(void)
{
    if (s_modal != NULL) {
        lv_obj_del(s_modal);
        s_modal = NULL;
    }
    s_modal_kind = HS_MODAL_NONE;
}

static lv_obj_t *hs_modal_begin(int w, int h, const char *title)
{
    hs_modal_close();
    s_modal = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_modal);
    lv_obj_set_pos(s_modal, 0, 0);
    lv_obj_set_size(s_modal, HS_W, HS_H);
    lv_obj_set_style_bg_color(s_modal, hs_col(0x000000u), 0);
    lv_obj_set_style_bg_opa(s_modal, LV_OPA_60, 0);
    lv_obj_add_flag(s_modal, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_modal, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_modal, hs_action_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_set_user_data(s_modal, (void *)(intptr_t)ACT_MODAL_CANCEL);

    lv_obj_t *box = lv_obj_create(s_modal);
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, (HS_W - w) / 2, (HS_H - h) / 2);
    lv_obj_set_size(box, w, h);
    lv_obj_set_style_bg_color(box, hs_col(s_pal.paper), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, hs_col(s_pal.ink), 0);
    lv_obj_set_style_border_width(box, 2, 0);
    lv_obj_set_style_border_opa(box, LV_OPA_COVER, 0);
    lv_obj_add_flag(box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(box, LV_OBJ_FLAG_EVENT_BUBBLE);
    /* 面板上的点在气泡到遮罩前先截断：遮罩只负责点外部取消。 */
    lv_obj_clear_flag(box, LV_OBJ_FLAG_EVENT_BUBBLE);
    hs_label(box, 18, 12, w - 36, title, harmonia_font_cjk(), s_pal.ink, LV_TEXT_ALIGN_LEFT);
    hs_rect(box, 0, 40, w, 1, s_pal.ink);
    return box;
}

static void hs_confirm_modal(hs_modal_t kind, const char *title,
                             const char *body, const char *ok_text)
{
    lv_obj_t *box = hs_modal_begin(360, 210, title);
    s_modal_kind = kind;
    hs_label(box, 18, 53, 324, body, harmonia_font_cjk(), s_pal.ink, LV_TEXT_ALIGN_LEFT);
    lv_obj_t *cancel = hs_clickable_rect(box, 18, 156, 154, 38, ACT_MODAL_CANCEL, NULL);
    lv_obj_set_style_border_color(cancel, hs_col(s_pal.ink), 0);
    lv_obj_set_style_border_width(cancel, 1, 0);
    lv_obj_t *cl = lv_label_create(cancel);
    lv_obj_remove_style_all(cl);
    lv_obj_set_size(cl, 154, 24);
    lv_obj_set_pos(cl, 0, 7);
    lv_obj_set_style_text_font(cl, harmonia_font_cjk(), 0);
    lv_obj_set_style_text_color(cl, hs_col(s_pal.ink), 0);
    lv_obj_set_style_text_align(cl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(cl, "取消");

    lv_obj_t *ok = hs_clickable_rect(box, 188, 156, 154, 38, ACT_MODAL_CONFIRM, NULL);
    lv_obj_set_style_bg_color(ok, hs_col(s_pal.orange), 0);
    lv_obj_set_style_bg_opa(ok, LV_OPA_COVER, 0);
    lv_obj_t *ol = lv_label_create(ok);
    lv_obj_remove_style_all(ol);
    lv_obj_set_size(ol, 154, 24);
    lv_obj_set_pos(ol, 0, 7);
    lv_obj_set_style_text_font(ol, harmonia_font_cjk(), 0);
    lv_obj_set_style_text_color(ol, hs_col(s_pal.ink), 0);
    lv_obj_set_style_text_align(ol, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(ol, ok_text);
}

/* ------------------------------------------------------------------------- */
/* 数据展示辅助                                                                */
/* ------------------------------------------------------------------------- */

static const char *hs_output_name(uint8_t p)
{
    if (p <= 2u) return "耳机";
    if (p == 3u) return "线路输出";
    if (p == 4u) return "直通";
    return "未知";
}

static const char *hs_hp_gain_name(uint8_t g)
{
    switch (g) {
    case 0: return "0.5V";
    case 1: return "1.0V";
    case 2: return "1.73V";
    default: return "0.5V";
    }
}

static const char *hs_sound_name(uint8_t p)
{
    switch (p) {
    case 0: return "原声";
    case 1: return "流行";
    case 2: return "古典";
    default: return "原声";
    }
}

static const char *hs_filter_name(uint8_t f)
{
    switch (f) {
    case CS43131_FILTER_FAST_LL: return "陡峭滚降";
    case CS43131_FILTER_SLOW_LL: return "最小相位";
    case CS43131_FILTER_SLOW_PC: return "线性相位";
    case CS43131_FILTER_NOS: return "无过采样";
    case CS43131_FILTER_FAST_PC: return "线性相位"; /* 旧五档兼容：展示为线性相位 */
    default: return "陡峭滚降";
    }
}

static const char *hs_loop_name(uint8_t m)
{
    switch (m) {
    case PLAYER_LOOP_ALL: return "全部循环";
    case PLAYER_LOOP_SINGLE: return "单曲循环";
    case PLAYER_LOOP_LIST: return "列表循环";
    default: return "列表循环";
    }
}

static void hs_sleep_name(char *buf, size_t sz)
{
    if (!sleep_timer_is_active()) {
        snprintf(buf, sz, "关");
        return;
    }
    uint32_t m = sleep_timer_get_minutes();
    if (m > 0u && (m % 60u) == 0u) {
        snprintf(buf, sz, "%u 小时", (unsigned)(m / 60u));
    } else {
        snprintf(buf, sz, "%u 分钟", (unsigned)m);
    }
}

static void hs_screen_off_name(uint32_t s, char *buf, size_t n)
{
    if (s > 0u && (s % 60u) == 0u) {
        snprintf(buf, n, "%u 分钟", (unsigned)(s / 60u));
    } else {
        snprintf(buf, n, "%u 秒", (unsigned)s);
    }
}

static const char *hs_rotation_name(uint16_t deg)
{
    switch (deg) {
    case 90: return "90°";
    case 180: return "180°";
    case 270: return "270°";
    default: return "不旋转";
    }
}

static void hs_cycle_sleep(void)
{
    static const uint8_t options[] = { 0, 15, 30, 45, 60, 120 };
    const int n = (int)(sizeof(options) / sizeof(options[0]));
    uint32_t cur = sleep_timer_is_active() ? sleep_timer_get_minutes() : 0u;
    int next = 0;
    for (int i = 0; i < n; ++i) {
        if ((uint32_t)options[i] == cur) {
            next = (i + 1) % n;
            break;
        }
    }
    sleep_timer_set(options[next]);
    char msg[48];
    if (options[next] == 0u) {
        snprintf(msg, sizeof(msg), "睡眠定时 / 关闭");
    } else {
        snprintf(msg, sizeof(msg), "睡眠定时 / %u 分钟", (unsigned)options[next]);
    }
    ui_toast_show(msg);
}

static void hs_cycle_loop(void)
{
    /* 用户给出的显示顺序：全部循环 → 列表循环 → 单曲循环。 */
    uint8_t cur = config_store_get_loop_mode();
    uint8_t next;
    if (cur == PLAYER_LOOP_ALL) next = PLAYER_LOOP_LIST;
    else if (cur == PLAYER_LOOP_LIST) next = PLAYER_LOOP_SINGLE;
    else next = PLAYER_LOOP_ALL;
    player_controller_set_loop_mode((player_loop_mode_t)next);
    char msg[48];
    snprintf(msg, sizeof(msg), "循环模式 / %s", hs_loop_name(next));
    ui_toast_show(msg);
}

static void hs_toggle_play_mode(void)
{
    bool now = config_store_get_shuffle();
    if (!now) {
        player_controller_set_loop_mode(PLAYER_LOOP_ALL);
        player_controller_set_shuffle(true);
        config_store_set_shuffle(true);
        ui_toast_show("播放模式 / 随机播放");
    } else {
        player_controller_set_shuffle(false);
        config_store_set_shuffle(false);
        ui_toast_show("播放模式 / 顺序播放");
    }
}

static void hs_cycle_screen_off(void)
{
    static const uint16_t options[] = { 15, 30, 60, 120, 300, 600 };
    const int n = (int)(sizeof(options) / sizeof(options[0]));
    uint32_t cur = config_store_get_screen_off_s();
    int next = 0;
    for (int i = 0; i < n; ++i) {
        if ((uint32_t)options[i] == cur) {
            next = (i + 1) % n;
            break;
        }
    }
    config_store_set_screen_off_s(options[next]);
    char msg[48];
    snprintf(msg, sizeof(msg), "屏幕超时 / %u 秒", (unsigned)options[next]);
    ui_toast_show(msg);
}

static void hs_cycle_lyrics_off(void)
{
    static const uint16_t options[] = { 60, 300, 600 };
    const int n = (int)(sizeof(options) / sizeof(options[0]));
    uint32_t cur = config_store_get_lyrics_timeout_s();
    int next = 0;
    for (int i = 0; i < n; ++i) {
        if ((uint32_t)options[i] == cur) {
            next = (i + 1) % n;
            break;
        }
    }
    config_store_set_lyrics_timeout_s(options[next]);
    char msg[48];
    snprintf(msg, sizeof(msg), "歌词超时 / %u 分钟", (unsigned)(options[next] / 60u));
    ui_toast_show(msg);
}

static void hs_cycle_rotation(void)
{
    static const uint16_t options[] = { 0, 90, 180, 270 };
    uint16_t cur = config_store_get_display_rotation();
    int next = 0;
    for (int i = 0; i < 4; ++i) {
        if (options[i] == cur) {
            next = (i + 1) % 4;
            break;
        }
    }
    uint16_t deg = options[next];
    if (!lvgl_port_set_display_rotation(deg)) {
        ui_toast_show("屏幕旋转失败");
        return;
    }
    config_store_set_display_rotation(deg);
    char msg[40];
    snprintf(msg, sizeof(msg), "旋转 / %s", hs_rotation_name(deg));
    ui_toast_show(msg);
}

static void hs_cycle_sound(void)
{
    uint8_t next = (uint8_t)((config_store_get_sound_preset() + 1u) % SOUND_PRESET_COUNT);
    if (sound_preset_apply(next) != ESP_OK) {
        ui_toast_show("音效切换失败");
        return;
    }
    char msg[40];
    snprintf(msg, sizeof(msg), "音效 / %s", hs_sound_name(next));
    ui_toast_show(msg);
}

static void hs_cycle_filter(void)
{
    static const uint8_t options[] = {
        CS43131_FILTER_FAST_LL, CS43131_FILTER_SLOW_LL,
        CS43131_FILTER_SLOW_PC, CS43131_FILTER_NOS
    };
    uint8_t cur = config_store_get_dac_filter();
    int next = 0;
    for (int i = 0; i < 4; ++i) {
        if (options[i] == cur) {
            next = (i + 1) % 4;
            break;
        }
    }
    uint8_t nf = options[next];
    if (cs43131_set_pcm_filter((cs43131_filter_t)nf) != ESP_OK) {
        ui_toast_show("滤波器切换失败");
        return;
    }
    config_store_set_dac_filter(nf);
    char msg[40];
    snprintf(msg, sizeof(msg), "滤波 / %s", hs_filter_name(nf));
    ui_toast_show(msg);
}

static void hs_apply_output_profile(uint8_t p)
{
    esp_err_t err = audio_set_output_profile(p);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "audio_set_output_profile(%u) failed: %s", (unsigned)p, esp_err_to_name(err));
        ui_toast_show("输出切换失败");
        return;
    }
    config_store_set_output_profile(p);
    char msg[48];
    snprintf(msg, sizeof(msg), "输出模式 / %s", hs_output_name(p));
    ui_toast_show(msg);
}

static void hs_output_tap(void)
{
    uint8_t p = config_store_get_output_profile();
    if (p <= 2u) {
        /* 耳机 → 线路：线路口固定满幅 1.73V，不改变记住的耳机增益。 */
        hs_apply_output_profile(3u);
        hs_rebuild();
        return;
    }
    if (p == 3u) {
        hs_confirm_modal(HS_MODAL_OUTPUT_DIRECT, "切换到直通输出？",
                         "直通模式仅用于外接音箱或高阻耳机。\n切换前请先调低音量，避免损伤听力或设备。",
                         "确定切换");
        return;
    }
    /* 直通 → 耳机（恢复配置里上一次耳机档位），形成完整的三态循环。 */
    uint8_t gain = config_store_get_hp_gain();
    if (gain > 2u) gain = 0u;
    hs_apply_output_profile(gain);
    hs_rebuild();
}

static void hs_hp_gain_tap(void)
{
    uint8_t p = config_store_get_output_profile();
    if (p > 2u) {
        ui_toast_show("请先切换到耳机输出");
        return;
    }
    uint8_t next = (uint8_t)((p + 1u) % 3u);
    esp_err_t err = audio_set_output_profile(next);
    if (err != ESP_OK) {
        ui_toast_show("增益切换失败");
        return;
    }
    config_store_set_hp_gain(next);
    config_store_set_output_profile(next);
    char msg[40];
    snprintf(msg, sizeof(msg), "耳机增益 / %s", hs_hp_gain_name(next));
    ui_toast_show(msg);
    hs_rebuild();
}

static void hs_unlock_apply_off(void)
{
    uint8_t cur = config_store_get_volume();
    /* 解锁期间手动调过音量就保留用户当前值；仍为 0 则恢复解锁前档位（跨重启时用默认档）。 */
    uint8_t restore = cur;
    if (restore == 0u) {
        restore = s_unlock_prev_volume > 0u ? s_unlock_prev_volume : CONFIG_STORE_VOLUME_DEFAULT;
    }
    config_store_set_volume_unlock(false, restore);
    if (!audio_bt_profile_active()) {
        audio_set_volume_level(restore);
    }
    ui_toast_show("音量上限已恢复");
    hs_rebuild();
}

static void hs_unlock_apply_on(void)
{
    uint8_t cur = config_store_get_volume();
    if (cur > 0u) {
        s_unlock_prev_volume = cur;
    }
    audio_set_volume_level(0);
    bt_service_note_volume(0);
    config_store_set_volume_unlock(true, 0);
    ui_toast_show("音量上限已解除 / 输出已静音");
    hs_rebuild();
}

/* ------------------------------------------------------------------------- */
/* 页面：播放                                                                 */
/* ------------------------------------------------------------------------- */

static void hs_row_text(int y, int h, const char *name, const char *value, int action)
{
    lv_obj_t *row = hs_clickable_rect(s_parent, 0, y, HS_W, h, action, NULL);
    hs_label(row, 20, (h - 21) / 2, 190, name, harmonia_font_cjk(), s_pal.ink, LV_TEXT_ALIGN_LEFT);
    hs_label(row, 186, (h - 21) / 2, 250, value, harmonia_font_cjk(), s_pal.orange, LV_TEXT_ALIGN_RIGHT);
    hs_rect(s_parent, HS_COL_X, y + h - 1, HS_W - 2 * HS_COL_X, 1, s_pal.secondary);
}

static void hs_toggle_row(int y, int h, const char *name, bool on, int action)
{
    lv_obj_t *row = hs_clickable_rect(s_parent, 0, y, HS_W, h, action, NULL);
    hs_label(row, 20, (h - 21) / 2, 240, name, harmonia_font_cjk(), s_pal.ink, LV_TEXT_ALIGN_LEFT);
    hs_label(row, 344, (h - 21) / 2, 56, on ? "开" : "关", harmonia_font_cjk(),
             s_pal.orange, LV_TEXT_ALIGN_RIGHT);
    hs_rect(row, 414, (h - 22) / 2, 22, 22, on ? s_pal.orange : s_pal.ink);
    hs_rect(s_parent, HS_COL_X, y + h - 1, HS_W - 2 * HS_COL_X, 1, s_pal.secondary);
}

static void hs_build_playback(void)
{
    hs_header("播放", "PLAYBACK");
    char buf[32];
    hs_row_text(88, 54, "循环模式", hs_loop_name(config_store_get_loop_mode()), ACT_PLAY_LOOP);
    hs_row_text(142, 54, "播放模式", config_store_get_shuffle() ? "随机播放" : "顺序播放", ACT_PLAY_MODE);
    hs_row_text(196, 54, "确定性随机", s_det_random ? "开" : "关", ACT_PLAY_DET_RANDOM);
    hs_sleep_name(buf, sizeof(buf));
    hs_row_text(250, 54, "睡眠定时", buf, ACT_PLAY_SLEEP);
    hs_label(s_parent, 20, 327, 420,
             "循环模式：全部循环 / 列表循环 / 单曲循环。\n"
             "播放模式：随机播放 / 顺序播放。\n"
             "睡眠定时到点后自动关闭播放器。",
             harmonia_font_cjk(), s_pal.mid_grey, LV_TEXT_ALIGN_LEFT);
}

/* ------------------------------------------------------------------------- */
/* 页面：音频输出                                                              */
/* ------------------------------------------------------------------------- */

static void hs_build_audio(void)
{
    hs_header("音频输出", "AUDIO OUTPUT");
    uint8_t p = config_store_get_output_profile();
    uint8_t g = config_store_get_hp_gain();
    if (g > 2u) g = 0u;
    bool headphones = (p <= 2u);
    hs_row_text(85, 44, "输出模式", hs_output_name(p), ACT_AUDIO_OUTPUT);
    hs_row_text(129, 44, "耳机增益", headphones ? hs_hp_gain_name(g) : "仅耳机模式",
                ACT_AUDIO_GAIN);
    hs_row_text(173, 44, "音效模式", hs_sound_name(config_store_get_sound_preset()),
                ACT_AUDIO_SOUND);
    hs_row_text(217, 44, "过采样滤波", hs_filter_name(config_store_get_dac_filter()),
                ACT_AUDIO_FILTER);
    hs_toggle_row(261, 44, "解除音量限制", config_store_get_volume_unlock(), ACT_AUDIO_UNLOCK);

    hs_label(s_parent, 18, 313, 426,
        "直通与1.73V增益仅用于外接音箱或高阻耳机。\n"
        "过采样滤波：\n"
        "陡峭滚降：20kHz内衰减最少，镜像抑制最彻底。\n"
        "最小相位：高频轻微滚降，振铃集中在信号之后。\n"
        "线性相位：全频段群延迟一致，时间关系不乱。\n"
        "无过采样：不做数字过采样，靠模拟滤波收尾。",
        harmonia_font_cjk(), s_pal.ink, LV_TEXT_ALIGN_LEFT);
}

/* ------------------------------------------------------------------------- */
/* 页面：蓝牙                                                                  */
/* ------------------------------------------------------------------------- */

static void hs_refresh_bt_state(bool force)
{
    if (s_bt_state_text == NULL || s_bt_state_dot == NULL) {
        return;
    }
    bool on = bt_service_is_enabled();
    if (!force && s_bt_shown_on == (int)on) {
        return;
    }
    s_bt_shown_on = (int)on;
    lv_label_set_text(s_bt_state_text, on ? "已开启" : "已关闭");
    lv_obj_set_style_bg_color(s_bt_state_dot, hs_col(on ? s_pal.orange : s_pal.ink), 0);
}

static void hs_build_bluetooth(void)
{
    hs_header("蓝牙", "BLUETOOTH");
    lv_obj_t *row = hs_clickable_rect(s_parent, 0, 88, HS_W, 56, ACT_BT_TOGGLE, NULL);
    hs_label(row, 20, 17, 230, "蓝牙开关", harmonia_font_cjk(), s_pal.ink, LV_TEXT_ALIGN_LEFT);
    s_bt_state_text = hs_label(row, 314, 17, 86, "", harmonia_font_cjk(),
                               s_pal.orange, LV_TEXT_ALIGN_RIGHT);
    s_bt_state_dot = lv_obj_create(row);
    lv_obj_remove_style_all(s_bt_state_dot);
    lv_obj_set_pos(s_bt_state_dot, 414, 17);
    lv_obj_set_size(s_bt_state_dot, 22, 22);
    lv_obj_set_style_bg_opa(s_bt_state_dot, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_bt_state_dot, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_bt_state_dot, LV_OBJ_FLAG_SCROLLABLE);
    s_bt_shown_on = -1;
    hs_refresh_bt_state(true);
    hs_rect(s_parent, HS_COL_X, 143, HS_W - 2 * HS_COL_X, 1, s_pal.secondary);

    int count = bt_store_count();
    char val[48];
    snprintf(val, sizeof(val), "%d 台设备  >", count);
    hs_row_text(144, 54, "配对设备", val, ACT_BT_LIST);
    hs_label(s_parent, 20, 226, 420,
             "点击已配对设备可直接回连。\n蓝牙关闭时请先打开蓝牙开关。",
             harmonia_font_cjk(), s_pal.mid_grey, LV_TEXT_ALIGN_LEFT);
}

static void hs_show_bt_list(void)
{
    int count = bt_store_count();
    if (count < 0) count = 0;
    if (count > BT_STORE_MAX_DEVICES) count = BT_STORE_MAX_DEVICES;
    int h = 96 + (count > 0 ? count * 46 : 40) + 54;
    lv_obj_t *box = hs_modal_begin(380, h, "已配对设备");
    s_modal_kind = HS_MODAL_BT_LIST;
    if (count == 0) {
        hs_label(box, 18, 58, 344, "暂无已配对设备", harmonia_font_cjk(),
                 s_pal.mid_grey, LV_TEXT_ALIGN_LEFT);
    } else {
        for (int i = 0; i < count; ++i) {
            bt_device_t dev;
            memset(&dev, 0, sizeof(dev));
            if (!bt_store_get(i, &dev)) continue;
            int y = 50 + i * 46;
            lv_obj_t *item = hs_clickable_rect(box, 10, y, 360, 42,
                                               ACT_BT_DEVICE + i, NULL);
            hs_label(item, 8, 10, 330, dev.name[0] ? dev.name : "未命名设备",
                     harmonia_font_cjk(), s_pal.ink, LV_TEXT_ALIGN_LEFT);
            hs_rect(box, 16, y + 43, 348, 1, s_pal.secondary);
        }
    }
    lv_obj_t *close = hs_clickable_rect(box, 18, h - 52, 344, 38, ACT_MODAL_CANCEL, NULL);
    lv_obj_set_style_border_color(close, hs_col(s_pal.ink), 0);
    lv_obj_set_style_border_width(close, 1, 0);
    lv_obj_t *cl = lv_label_create(close);
    lv_obj_remove_style_all(cl);
    lv_obj_set_size(cl, 344, 24);
    lv_obj_set_pos(cl, 0, 7);
    lv_obj_set_style_text_font(cl, harmonia_font_cjk(), 0);
    lv_obj_set_style_text_color(cl, hs_col(s_pal.ink), 0);
    lv_obj_set_style_text_align(cl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(cl, "关闭");
}

/* ------------------------------------------------------------------------- */
/* 页面：显示 / 电源                                                           */
/* ------------------------------------------------------------------------- */

static void hs_build_display(void)
{
    hs_header("显示", "DISPLAY");
    char buf[32];
    hs_screen_off_name(config_store_get_screen_off_s(), buf, sizeof(buf));
    hs_row_text(88, 54, "屏幕超时", buf, ACT_DISPLAY_OFF);
    hs_screen_off_name(config_store_get_lyrics_timeout_s(), buf, sizeof(buf));
    hs_row_text(142, 54, "歌词显示超时", buf, ACT_DISPLAY_LYRIC_OFF);
    hs_row_text(196, 54, "旋转方向", hs_rotation_name(config_store_get_display_rotation()),
                ACT_DISPLAY_ROTATE);
    hs_label(s_parent, 20, 286, 420,
             "屏幕超时：\n"
             "15秒 / 30秒 / 1分钟 / 2分钟 / 5分钟 / 10分钟\n"
             "歌词显示超时：1分钟 / 5分钟 / 10分钟\n"
             "旋转方向：不旋转 / 90 / 180 / 270 度",
             harmonia_font_cjk(), s_pal.mid_grey, LV_TEXT_ALIGN_LEFT);
}

static void hs_refresh_power_values(bool force)
{
    if (s_power_charge_text == NULL || s_power_voltage_text == NULL) {
        return;
    }
    uint32_t now = lv_tick_get();
    if (!force && (uint32_t)(now - s_power_last_ms) < 1000u) {
        return;
    }
    s_power_last_ms = now;
    battery_info_t info;
    memset(&info, 0, sizeof(info));
    esp_err_t err = battery_read_info(&info);
    bool ok = (err == ESP_OK && info.available);
    bool active_charge = ok && info.charging && info.charge_stage != AXP2101_CHG_DONE;
    lv_label_set_text(s_power_charge_text, ok ? (active_charge ? "是" : "否") : "未知");
    char vbuf[24];
    if (ok) snprintf(vbuf, sizeof(vbuf), "%u mV", (unsigned)info.vbat_mv);
    else snprintf(vbuf, sizeof(vbuf), "未知");
    lv_label_set_text(s_power_voltage_text, vbuf);
}

static void hs_build_power(void)
{
    hs_header("电源管理", "POWER");
    /* 这两行只读；动态值标签直接放在行容器里，避免再叠一层静态占位文本。 */
    lv_obj_t *row_charge = hs_hit(s_parent, 0, 88, HS_W, 54, -1, NULL);
    hs_label(row_charge, 20, 16, 190, "当前充电状态", harmonia_font_cjk(),
             s_pal.ink, LV_TEXT_ALIGN_LEFT);
    s_power_charge_text = hs_label(row_charge, 186, 16, 250, "…", harmonia_font_cjk(),
                                   s_pal.orange, LV_TEXT_ALIGN_RIGHT);
    hs_rect(s_parent, HS_COL_X, 141, HS_W - 2 * HS_COL_X, 1, s_pal.secondary);
    lv_obj_t *row_volt = hs_hit(s_parent, 0, 142, HS_W, 54, -1, NULL);
    hs_label(row_volt, 20, 16, 190, "电池电压", harmonia_font_cjk(),
             s_pal.ink, LV_TEXT_ALIGN_LEFT);
    s_power_voltage_text = hs_label(row_volt, 186, 16, 250, "", harmonia_font_cjk(),
                                    s_pal.orange, LV_TEXT_ALIGN_RIGHT);
    hs_rect(s_parent, HS_COL_X, 195, HS_W - 2 * HS_COL_X, 1, s_pal.secondary);
    s_power_last_ms = 0;
    hs_refresh_power_values(true);
    hs_toggle_row(196, 54, "电池健康保护", config_store_get_batt_care(), ACT_POWER_CARE);
    if (config_store_get_batt_care()) {
        hs_label(s_parent, 20, 276, 420,
                 "电池健康保护已开启：电量较高时将限制继续充电，\n"
                 "以延缓电池老化。充电阈值由电池管理硬件统一执行。",
                 harmonia_font_cjk(), s_pal.mid_grey, LV_TEXT_ALIGN_LEFT);
    }
}

/* ------------------------------------------------------------------------- */
/* 页面：主题·时钟                                                             */
/* ------------------------------------------------------------------------- */

static void hs_show_theme_list(void)
{
    lv_obj_t *box = hs_modal_begin(380, 196, "选择主题");
    s_modal_kind = HS_MODAL_THEME_LIST;
    for (int i = 0; i < HS_THEME_COUNT; ++i) {
        int y = 49 + i * 45;
        lv_obj_t *item = hs_clickable_rect(box, 10, y, 360, 41,
                                           ACT_THEME_ITEM + i, NULL);
        char txt[48];
        snprintf(txt, sizeof(txt), "%s%s", (i == s_theme_idx) ? "当前 / " : "", k_theme_names[i]);
        hs_label(item, 10, 10, 320, txt, harmonia_font_cjk(),
                 (i == s_theme_idx) ? s_pal.orange : s_pal.ink, LV_TEXT_ALIGN_LEFT);
        hs_rect(box, 16, y + 42, 348, 1, s_pal.secondary);
    }
    hs_label(box, 18, 143, 344, "点击名称即可直接切换主题", harmonia_font_cjk(),
             s_pal.mid_grey, LV_TEXT_ALIGN_LEFT);
}

static void hs_show_clock_list(void)
{
    lv_obj_t *box = hs_modal_begin(380, 250, "待机时钟风格");
    s_modal_kind = HS_MODAL_CLOCK_LIST;
    bool cur = watchface_get_awake_style();
    for (int i = 0; i < HS_CLOCK_COUNT; ++i) {
        int y = 49 + i * 45;
        lv_obj_t *item = hs_clickable_rect(box, 10, y, 360, 41,
                                           ACT_CLOCK_ITEM + i, NULL);
        char txt[48];
        snprintf(txt, sizeof(txt), "%s%s", ((i != 0) == cur) ? "当前 / " : "", k_clock_names[i]);
        hs_label(item, 10, 10, 320, txt, harmonia_font_cjk(),
                 ((i != 0) == cur) ? s_pal.orange : s_pal.ink, LV_TEXT_ALIGN_LEFT);
        hs_rect(box, 16, y + 42, 348, 1, s_pal.secondary);
    }
    lv_obj_t *close = hs_clickable_rect(box, 18, 192, 344, 38, ACT_MODAL_CANCEL, NULL);
    lv_obj_set_style_border_color(close, hs_col(s_pal.ink), 0);
    lv_obj_set_style_border_width(close, 1, 0);
    lv_obj_t *cl = lv_label_create(close);
    lv_obj_remove_style_all(cl);
    lv_obj_set_size(cl, 344, 24);
    lv_obj_set_pos(cl, 0, 7);
    lv_obj_set_style_text_font(cl, harmonia_font_cjk(), 0);
    lv_obj_set_style_text_color(cl, hs_col(s_pal.ink), 0);
    lv_obj_set_style_text_align(cl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(cl, "关闭");
}

static void hs_build_theme(void)
{
    hs_header("主题·时钟", "THEME / CLOCK");
    hs_row_text(88, 54, "切换主题", k_theme_names[s_theme_idx], ACT_THEME_SELECT);
    bool awake = watchface_get_awake_style();
    hs_row_text(142, 54, "待机时钟风格", awake ? k_clock_names[1] : k_clock_names[0],
                ACT_CLOCK_SELECT);
    hs_label(s_parent, 20, 230, 420,
             "点击右侧主题名称，在列表中选择即可直接切换。\n"
             "待机时钟风格可选标准作战或初号机觉醒。\n"
             "低电量且未充电时，仍会优先显示紧急事态。",
             harmonia_font_cjk(), s_pal.mid_grey, LV_TEXT_ALIGN_LEFT);
}

/* ------------------------------------------------------------------------- */
/* 页面：飞地 / 关于                                                           */
/* ------------------------------------------------------------------------- */

static void hs_build_enclave(void)
{
    hs_header("飞地", "ENCLAVE");
    hs_row_text(88, 58, "进入飞地  >", "", ACT_ENCLAVE_ENTER);
    hs_label(s_parent, 20, 190, 420,
             "飞地与交互域互斥，需重启进入，\n进入后播放器停止工作。",
             harmonia_font_cjk(), s_pal.orange, LV_TEXT_ALIGN_LEFT);
    hs_label(s_parent, 20, 272, 420,
             "飞地模式提供 USB 声卡 / USB 传歌等独立功能。\n"
             "进入前会保存播放进度并关闭音频输出。",
             harmonia_font_cjk(), s_pal.mid_grey, LV_TEXT_ALIGN_LEFT);
}

static void hs_build_about(void)
{
    hs_header("关于", "ABOUT");
    const esp_app_desc_t *desc = esp_app_get_description();
    hs_row_text(88, 54, "固件版本", (desc != NULL && desc->version[0]) ? desc->version : "--", -1);
    hs_row_text(142, 54, "设备名称", "Fake Pod Nano Pro", -1);
    hs_row_text(196, 54, "解码芯片", "CS43131", -1);

    char storage[64] = "--";
    uint64_t total = 0, free_bytes = 0;
    if (esp_vfs_fat_info("/sdcard", &total, &free_bytes) == ESP_OK && total > 0u) {
        uint64_t tenths = (total * 10u) / (1024u * 1024u * 1024u);
        uint64_t used_pct = ((total - free_bytes) * 100u) / total;
        snprintf(storage, sizeof(storage), "%u.%u GB · 已用 %u%%",
                 (unsigned)(tenths / 10u), (unsigned)(tenths % 10u), (unsigned)used_pct);
    }
    hs_row_text(250, 54, "存储卡容量", storage, -1);
    hs_label(s_parent, 20, 337, 420,
             "Harmonia Player\n开放、专注音乐播放的播放器固件。",
             harmonia_font_cjk(), s_pal.mid_grey, LV_TEXT_ALIGN_LEFT);
}

/* ------------------------------------------------------------------------- */
/* 根九宫格                                                                    */
/* ------------------------------------------------------------------------- */

static const int k_root_actions[9] = {
    ACT_OPEN_PLAYBACK, ACT_OPEN_AUDIO, ACT_OPEN_BLUETOOTH,
    ACT_OPEN_DISPLAY, ACT_OPEN_POWER, ACT_OPEN_THEME,
    -1, ACT_OPEN_ENCLAVE, ACT_OPEN_ABOUT
};
static const char *const k_root_names[9] = {
    "播放", "音频输出", "蓝牙", "显示", "电源管理", "主题", "", "飞地", "关于"
};

static void hs_build_root(void)
{
    /* 根页右上保留一个无文字的返回按钮，不恢复旧的大标题与“09项功能”。 */
    lv_obj_t *back = hs_clickable_rect(s_parent, 402, 10, 46, 38, ACT_ROOT_BACK, NULL);
    lv_obj_set_style_border_color(back, hs_col(s_pal.ink), 0);
    lv_obj_set_style_border_width(back, 2, 0);
    lv_obj_t *bl = lv_label_create(back);
    lv_obj_remove_style_all(bl);
    lv_obj_set_size(bl, 46, 30);
    lv_obj_set_pos(bl, 0, 3);
    lv_obj_set_style_text_font(bl, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(bl, hs_col(s_pal.ink), 0);
    lv_obj_set_style_text_align(bl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(bl, "<");

    const int top = 56;
    const int cell_w = 153;
    const int cell_h = 134;
    hs_rect(s_parent, 0, top, HS_W, 2, s_pal.ink);
    hs_rect(s_parent, 0, top + cell_h, HS_W, 1, s_pal.ink);
    hs_rect(s_parent, 0, top + 2 * cell_h, HS_W, 1, s_pal.ink);
    hs_rect(s_parent, 0, top + 3 * cell_h, HS_W, 2, s_pal.ink);
    hs_rect(s_parent, cell_w, top, 1, HS_H - top, s_pal.ink);
    hs_rect(s_parent, cell_w * 2, top, 1, HS_H - top, s_pal.ink);

    for (int i = 0; i < 9; ++i) {
        if (k_root_actions[i] < 0) {
            continue;
        }
        int col = i % 3;
        int row = i / 3;
        int x = col * cell_w;
        int y = top + row * cell_h;
        lv_obj_t *hit = hs_clickable_rect(s_parent, x, y, cell_w, cell_h,
                                          k_root_actions[i], NULL);
        const char *icon = LV_SYMBOL_LIST;
        switch (i) {
        case 0: icon = LV_SYMBOL_PLAY; break;
        case 1: icon = LV_SYMBOL_VOLUME_MAX; break;
        case 2: icon = LV_SYMBOL_BLUETOOTH; break;
        case 3: icon = LV_SYMBOL_IMAGE; break;
        case 4: icon = LV_SYMBOL_POWER; break;
        case 5: icon = LV_SYMBOL_EYE_OPEN; break;
        case 7: icon = LV_SYMBOL_UPLOAD; break;
        case 8: icon = LV_SYMBOL_LIST; break;
        default: break;
        }
        /* 图标是旧 16px 字体的 200%：Montserrat 32，居中成第一行。 */
        lv_obj_t *il = hs_label(hit, 0, 24, cell_w, icon, &lv_font_montserrat_32,
                                s_pal.ink, LV_TEXT_ALIGN_CENTER);
        lv_obj_set_style_text_line_space(il, 0, 0);
        hs_label(hit, 0, 80, cell_w, k_root_names[i], harmonia_font_cjk(),
                 s_pal.ink, LV_TEXT_ALIGN_CENTER);
    }
}

static void hs_build_current(void)
{
    switch (s_page) {
    case HS_PAGE_ROOT: hs_build_root(); break;
    case HS_PAGE_PLAYBACK: hs_build_playback(); break;
    case HS_PAGE_AUDIO: hs_build_audio(); break;
    case HS_PAGE_BLUETOOTH: hs_build_bluetooth(); break;
    case HS_PAGE_DISPLAY: hs_build_display(); break;
    case HS_PAGE_POWER: hs_build_power(); break;
    case HS_PAGE_THEME: hs_build_theme(); break;
    case HS_PAGE_ENCLAVE: hs_build_enclave(); break;
    case HS_PAGE_ABOUT: hs_build_about(); break;
    default: hs_build_root(); break;
    }
}

static void hs_rebuild(void)
{
    if (s_parent == NULL) {
        return;
    }
    hs_modal_close();
    s_bt_state_text = NULL;
    s_bt_state_dot = NULL;
    s_bt_shown_on = -1;
    s_power_charge_text = NULL;
    s_power_voltage_text = NULL;
    hs_palette_apply();
    lv_obj_set_style_bg_color(s_parent, hs_col(s_pal.paper), 0);
    lv_obj_set_style_bg_opa(s_parent, LV_OPA_COVER, 0);
    lv_obj_clean(s_parent);
    hs_build_current();
}

static void hs_page_enter(hs_page_t page)
{
    s_page = page;
    hs_rebuild();
}

/* ------------------------------------------------------------------------- */
/* 动作分发                                                                    */
/* ------------------------------------------------------------------------- */

static void hs_enter_enclave(void)
{
    hs_modal_close();
    player_controller_save_last_position();
    config_store_flush_pending(true);
    player_controller_shutdown_audio_for_switch();
    esp_err_t err = fw_switch_to_inner();
    if (err != ESP_OK) {
        audio_recover_after_failed_shutdown();
        ESP_LOGW(TAG, "request inner world failed: %s", esp_err_to_name(err));
        ui_toast_show("飞地 / 切换失败");
        hs_rebuild();
        return;
    }
    ui_toast_show("正在重启进入飞地…");
    /* fw_switch_to_inner 已写 RTC 请求位，随后重启；此处不销毁 LVGL 对象。 */
}

static void hs_action_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) {
        return;
    }
    lv_obj_t *target = lv_event_get_current_target(e);
    intptr_t action = (intptr_t)lv_obj_get_user_data(target);
    if (s_parent == NULL) {
        return;
    }

    if (action == ACT_MODAL_CANCEL) {
        hs_modal_close();
        return;
    }
    if (action == ACT_MODAL_CONFIRM) {
        hs_modal_t kind = s_modal_kind;
        hs_modal_close();
        if (kind == HS_MODAL_OUTPUT_DIRECT) {
            hs_apply_output_profile(4);
            hs_rebuild();
        } else if (kind == HS_MODAL_UNLOCK_ON) {
            hs_unlock_apply_on();
        } else if (kind == HS_MODAL_ENCLAVE) {
            hs_enter_enclave();
        }
        return;
    }
    if (action >= ACT_THEME_ITEM && action < ACT_THEME_ITEM + HS_THEME_COUNT) {
        uint8_t next = (uint8_t)(action - ACT_THEME_ITEM);
        bool changed = (next != s_theme_idx);
        s_theme_idx = next;
        config_store_set_ui_theme(s_theme_idx);
        hs_modal_close();
        hs_palette_apply();
        hs_rebuild();
        if (changed) {
            /* 全屏直绘缓存、对象颜色和字色都在创建时确定；写入配置后短暂展示新设置配色，
             * 再让主界面按新主题完整重建，避免旧画布与新对象混色。 */
            ui_toast_show("正在应用主题…");
            s_theme_restart_pending = true;
            s_theme_restart_at = lv_tick_get() + 450u;
        } else {
            ui_toast_show(k_theme_names[s_theme_idx]);
        }
        return;
    }
    if (action >= ACT_CLOCK_ITEM && action < ACT_CLOCK_ITEM + HS_CLOCK_COUNT) {
        int idx = (int)(action - ACT_CLOCK_ITEM);
        config_store_set_clock_style(idx != 0);
        watchface_set_awake_style(idx != 0);
        hs_modal_close();
        hs_rebuild();
        ui_toast_show(k_clock_names[idx]);
        return;
    }
    if (action >= ACT_BT_DEVICE && action < ACT_BT_DEVICE + BT_STORE_MAX_DEVICES) {
        int idx = (int)(action - ACT_BT_DEVICE);
        if (!bt_service_is_enabled()) {
            hs_modal_close();
            ui_toast_show("请先开启蓝牙");
            return;
        }
        bt_device_t dev;
        memset(&dev, 0, sizeof(dev));
        if (bt_store_get(idx, &dev)) {
            bt_service_connect_index(idx);
            char msg[72];
            snprintf(msg, sizeof(msg), "正在连接 / %s", dev.name[0] ? dev.name : "蓝牙设备");
            ui_toast_show(msg);
        }
        hs_modal_close();
        hs_rebuild();
        return;
    }

    switch (action) {
    case ACT_ROOT_BACK:
        if (s_on_close != NULL) s_on_close();
        return;
    case ACT_BACK_TO_ROOT:
        hs_page_enter(HS_PAGE_ROOT);
        return;
    case ACT_OPEN_PLAYBACK: hs_page_enter(HS_PAGE_PLAYBACK); return;
    case ACT_OPEN_AUDIO: hs_page_enter(HS_PAGE_AUDIO); return;
    case ACT_OPEN_BLUETOOTH: hs_page_enter(HS_PAGE_BLUETOOTH); return;
    case ACT_OPEN_DISPLAY: hs_page_enter(HS_PAGE_DISPLAY); return;
    case ACT_OPEN_POWER: hs_page_enter(HS_PAGE_POWER); return;
    case ACT_OPEN_THEME: hs_page_enter(HS_PAGE_THEME); return;
    case ACT_OPEN_ENCLAVE: hs_page_enter(HS_PAGE_ENCLAVE); return;
    case ACT_OPEN_ABOUT: hs_page_enter(HS_PAGE_ABOUT); return;

    case ACT_PLAY_LOOP: hs_cycle_loop(); hs_rebuild(); return;
    case ACT_PLAY_MODE: hs_toggle_play_mode(); hs_rebuild(); return;
    case ACT_PLAY_DET_RANDOM:
        s_det_random = !s_det_random;
        config_store_set_shuffle_deterministic(s_det_random);
        player_controller_set_shuffle_deterministic(s_det_random);
        ui_toast_show(s_det_random ? "确定性随机 / 开" : "确定性随机 / 关");
        hs_rebuild();
        return;
    case ACT_PLAY_SLEEP: hs_cycle_sleep(); hs_rebuild(); return;

    case ACT_AUDIO_OUTPUT: hs_output_tap(); return;
    case ACT_AUDIO_GAIN: hs_hp_gain_tap(); return;
    case ACT_AUDIO_SOUND: hs_cycle_sound(); hs_rebuild(); return;
    case ACT_AUDIO_FILTER: hs_cycle_filter(); hs_rebuild(); return;
    case ACT_AUDIO_UNLOCK:
        if (config_store_get_volume_unlock()) {
            hs_unlock_apply_off();
        } else {
            hs_confirm_modal(HS_MODAL_UNLOCK_ON, "解除音量限制？",
                             "解除后输出档位可超过安全上限。\n请先调低音量，注意听力与设备安全。\n此设置重启后仍然生效。",
                             "解除限制");
        }
        return;

    case ACT_BT_TOGGLE: {
        bool on = !bt_service_is_enabled();
        bt_service_set_enabled(on);
        ui_toast_show(on ? "蓝牙已开启" : "蓝牙已关闭");
        hs_rebuild();
        return;
    }
    case ACT_BT_LIST: hs_show_bt_list(); return;

    case ACT_DISPLAY_OFF: hs_cycle_screen_off(); hs_rebuild(); return;
    case ACT_DISPLAY_LYRIC_OFF: hs_cycle_lyrics_off(); hs_rebuild(); return;
    case ACT_DISPLAY_ROTATE: hs_cycle_rotation(); hs_rebuild(); return;

    case ACT_POWER_CARE: {
        bool on = !config_store_get_batt_care();
        config_store_set_batt_care(on);
        esp_err_t err = battery_set_health_protection(on);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "battery health protection apply failed: %s", esp_err_to_name(err));
        }
        hs_rebuild();
        ui_toast_show(on ? "电池健康保护已开启" : "电池健康保护已关闭");
        return;
    }

    case ACT_THEME_SELECT: hs_show_theme_list(); return;
    case ACT_CLOCK_SELECT: hs_show_clock_list(); return;
    case ACT_ENCLAVE_ENTER:
        hs_confirm_modal(HS_MODAL_ENCLAVE, "进入飞地？",
                         "将保存播放进度并重启。\n进入飞地后播放器停止工作。",
                         "重启进入");
        return;
    default:
        return;
    }
}

/* ------------------------------------------------------------------------- */
/* 对外入口                                                                    */
/* ------------------------------------------------------------------------- */

void harmonia_settings_open(lv_obj_t *parent, void (*on_close)(void))
{
    s_parent = parent;
    s_on_close = on_close;
    s_page = HS_PAGE_ROOT;
    s_modal = NULL;
    s_modal_kind = HS_MODAL_NONE;
    s_bt_state_text = NULL;
    s_bt_state_dot = NULL;
    s_bt_shown_on = -1;
    s_power_charge_text = NULL;
    s_power_voltage_text = NULL;
    s_theme_idx = config_store_get_ui_theme();
    if (s_theme_idx >= HS_THEME_COUNT) {
        s_theme_idx = 0;
    }
    s_det_random = config_store_get_shuffle_deterministic();
    s_theme_restart_pending = false;
    hs_palette_apply();
    hs_rebuild();
}

void harmonia_settings_tick(void)
{
    if (s_parent == NULL) {
        return;
    }
    if (s_theme_restart_pending && (int32_t)(lv_tick_get() - s_theme_restart_at) >= 0) {
        s_theme_restart_pending = false;
        config_store_flush_pending(true);
        esp_restart();
        return;
    }
    if (s_page == HS_PAGE_BLUETOOTH) {
        hs_refresh_bt_state(false);
    } else if (s_page == HS_PAGE_POWER) {
        hs_refresh_power_values(false);
    }
}

void harmonia_settings_cleanup(void)
{
    hs_modal_close();
    s_parent = NULL;
    s_theme_restart_pending = false;
    s_on_close = NULL;
    s_modal = NULL;
    s_modal_kind = HS_MODAL_NONE;
    s_bt_state_text = NULL;
    s_bt_state_dot = NULL;
    s_power_charge_text = NULL;
    s_power_voltage_text = NULL;
}

