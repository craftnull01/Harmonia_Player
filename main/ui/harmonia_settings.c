// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

/*
 * Harmonia 系统设置（交互域）
 *
 * 视觉沿用 Harmonia Grid 4.0：暖纸、墨黑 1px 网格、信号橙只标“开/当前值”。
 * 九宫格保持 3×3 固定位置，第 7 格为日期时间；各子页由同一套轻量 LVGL 对象构建，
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
#include "core/storage/playlist_store.h"
#include "core/system/fw_switch.h"
#include "core/ui/lvgl_port.h"
#include "core/utils/power_service.h"
#include "core/utils/sleep_timer.h"
#include "core/utils/task_psram.h"
#include "ui/harmonia_fonts/harmonia_fonts.h"
#include "ui/harmonia_toggle.h"
#include "ui/now_playing.h"
#include "ui/time_date_popup.h"
#include "ui/toast.h"
#include "ui/watchface.h"

#include "esp_app_desc.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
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
    HS_PAGE_TIME,
    HS_PAGE_ENCLAVE,
    HS_PAGE_ABOUT,
} hs_page_t;

typedef enum {
    HS_MODAL_NONE = 0,
    HS_MODAL_OUTPUT_DIRECT,
    HS_MODAL_UNLOCK_ON,
    HS_MODAL_ENCLAVE,
    HS_MODAL_BT_LIST,
    HS_MODAL_BT_DELETE,
    HS_MODAL_BT_SCAN,
    HS_MODAL_RESCAN,
    HS_MODAL_THEME_LIST,
    HS_MODAL_CLOCK_LIST,
    HS_MODAL_OPTION_LIST,
} hs_modal_t;

typedef enum {
    HS_LIST_LOOP = 0,
    HS_LIST_PLAY_MODE,
    HS_LIST_SLEEP,
    HS_LIST_OUTPUT,
    HS_LIST_HP_GAIN,
    HS_LIST_SOUND,
    HS_LIST_FILTER,
    HS_LIST_SCREEN_OFF,
    HS_LIST_LYRICS_OFF,
    HS_LIST_ROTATE,
    HS_LIST_THEME,
    HS_LIST_CLOCK,
    HS_LIST_TIME_FORMAT,
} hs_list_kind_t;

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
static const char *const k_clock_names[] = { "黑胶唱机", "标准作战", "初号机觉醒" };
#define HS_CLOCK_COUNT ((int)(sizeof(k_clock_names) / sizeof(k_clock_names[0])))
#define HS_BT_SCAN_MAX 16
#define HS_BT_SCAN_PENDING_MS 700u
/* 确认弹窗统一放大 15%（16px 基础字 × 295/256）并共用对称按钮布局。 */
#define HS_CONFIRM_ZOOM 295
#define HS_CONFIRM_W 400
#define HS_CONFIRM_H 232
#define HS_CONFIRM_BTN_W 172
#define HS_CONFIRM_BTN_H 42
#define HS_CONFIRM_BTN_GAP 16
/* 已配对设备弹窗按需求独立放大 50%（16px × 384/256），行高同步扩开。 */
#define HS_BT_LIST_W 400
#define HS_BT_LIST_ZOOM 384
#define HS_BT_LIST_ROW_H 56

static hs_palette_t s_pal;
static uint8_t s_theme_idx = 0;
static bool s_theme_restart_pending = false;
static uint32_t s_theme_restart_at = 0;
/* 解除限制会按安全流程把当前音量清零；同一次开机内记住解锁前的档位，关闭时恢复。 */
static uint8_t s_unlock_prev_volume = CONFIG_STORE_VOLUME_DEFAULT;

static lv_obj_t *s_parent = NULL;
static lv_obj_t *s_modal = NULL;
static void (*s_on_close)(void) = NULL;
static hs_page_t s_page = HS_PAGE_ROOT;
static hs_modal_t s_modal_kind = HS_MODAL_NONE;
/* 通用列表选择弹窗当前对应的设置项；选项动作只携带索引，视图销毁后仍能正确分发。 */
static hs_list_kind_t s_list_kind = HS_LIST_LOOP;

/* 主定时器只更新两个需要异步/周期读硬件的页面，避免销毁正在使用的对象。 */
static lv_obj_t *s_bt_state_toggle = NULL;
static int s_bt_shown_on = -1;
/* 蓝牙搜索弹窗：按 bt_service 的异步结果原地更新，不随每次扫描结果重建对象。 */
static lv_obj_t *s_bt_scan_status = NULL;
static lv_obj_t *s_bt_scan_list = NULL;
static lv_obj_t *s_bt_scan_rows[HS_BT_SCAN_MAX];
static lv_obj_t *s_bt_scan_names[HS_BT_SCAN_MAX];
static lv_obj_t *s_bt_scan_rssi[HS_BT_SCAN_MAX];
static uint32_t s_bt_scan_wait_until = 0;
static uint32_t s_bt_scan_last_poll = 0;
static lv_obj_t *s_power_charge_text = NULL;
static lv_obj_t *s_power_voltage_text = NULL;
static lv_obj_t *s_bt_pair_value = NULL;
static int s_bt_pair_shown = -1;
static lv_obj_t *s_bt_codec_value = NULL;   /* 蓝牙编码行右侧值标签 */
static lv_obj_t *s_bt_note = NULL;          /* 底部编码说明（当前编码 + LDAC 音质） */
static char s_bt_note_last[96] = "";        /* 上次写入的说明文本 */
/* 删除确认保存在遮罩下，确认回调关闭弹窗后还要靠它分发异步删除动作。 */
static int s_bt_delete_idx = -1;
static char s_bt_delete_name[BT_STORE_NAME_MAX];
static uint32_t s_power_last_ms = 0;
static lv_obj_t *s_time_date_text = NULL;
static lv_obj_t *s_time_clock_text = NULL;
static lv_obj_t *s_time_tz_text = NULL;
static lv_obj_t *s_time_fmt_text = NULL;
static uint32_t s_time_last_ms = 0;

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
    ACT_PLAY_SLEEP,
    ACT_PLAY_RESCAN,
    ACT_AUDIO_OUTPUT,
    ACT_AUDIO_GAIN,
    ACT_AUDIO_SOUND,
    ACT_AUDIO_FILTER,
    ACT_AUDIO_UNLOCK,
    ACT_BT_TOGGLE,
    ACT_BT_CODEC,
    ACT_BT_LIST,
    ACT_BT_SEARCH,
    ACT_BT_RESCAN,
    ACT_DISPLAY_OFF,
    ACT_DISPLAY_LYRIC_OFF,
    ACT_DISPLAY_ROTATE,
    ACT_POWER_CARE,
    ACT_THEME_SELECT,
    ACT_CLOCK_SELECT,
    ACT_ENCLAVE_ENTER,
    ACT_OPEN_TIME,
    ACT_TIME_DATE,
    ACT_TIME_TIME,
    ACT_TIME_TZ,
    ACT_TIME_FORMAT,
    ACT_BT_DEVICE = 160,
    ACT_BT_SCAN_DEVICE = 180,
    ACT_THEME_ITEM = 200,
    ACT_CLOCK_ITEM = 220,
    ACT_BT_DELETE = 240,
    ACT_LIST_ITEM = 300,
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

static lv_obj_t *hs_rect(lv_obj_t *p, int x, int y, int w, int h, uint32_t color)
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
    return o;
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

/* 底部说明统一用 24px 全字库按 90% 缩放（约 21.6px），与 24px 的设置项形成层级。
 * LVGL 的 transform 不参与换行排版，对象宽度要按缩放倍数反算，
 * 这样可见宽度才是指定值，既不会提前折行，也不会越出右侧屏幕边界。 */
#define HS_NOTE90_ZOOM 230
static lv_obj_t *hs_note90_label(lv_obj_t *parent, int x, int y, int visible_w,
                                 const char *text, uint32_t color)
{
    int layout_w = (visible_w * 256 + HS_NOTE90_ZOOM - 1) / HS_NOTE90_ZOOM;
    lv_obj_t *o = hs_label(parent, x, y, layout_w, text,
                           harmonia_font_content(), color, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_text_line_space(o, 0, 0);
    lv_obj_set_style_transform_zoom(o, HS_NOTE90_ZOOM, 0);
    lv_obj_set_style_transform_pivot_x(o, 0, 0);
    lv_obj_set_style_transform_pivot_y(o, 0, 0);
    return o;
}

static lv_obj_t *hs_note90(int x, int y, int visible_w, const char *text, uint32_t color)
{
    return hs_note90_label(s_parent, x, y, visible_w, text, color);
}

/* 设置项统一用现有 16px 点阵字做 +50% 变换：左列以左上为锚，右值以右上为锚，
   避免重新打包字体，也避免把长值推到屏幕之外。 */
static void hs_scale_item_label(lv_obj_t *label, bool right_anchor)
{
    if (label == NULL) return;
    lv_obj_set_style_transform_zoom(label, 384, 0);
    lv_obj_set_style_transform_pivot_x(label, right_anchor ? 250 : 0, 0);
    lv_obj_set_style_transform_pivot_y(label, 0, 0);
}

static void hs_zoom_from_origin(lv_obj_t *label, int zoom)
{
    if (label == NULL) return;
    lv_obj_set_style_transform_zoom(label, zoom, 0);
    lv_obj_set_style_transform_pivot_x(label, 0, 0);
    lv_obj_set_style_transform_pivot_y(label, 0, 0);
}

/* 按钮文案围绕对象几何中心缩放，两个等高按钮里的文字自然严格纵对齐。 */
static void hs_button_label(lv_obj_t *btn, const char *text, int zoom)
{
    lv_obj_t *label = lv_label_create(btn);
    lv_obj_remove_style_all(label);
    lv_obj_set_style_text_font(label, harmonia_font_cjk(), 0);
    lv_obj_set_style_text_color(label, hs_col(s_pal.ink), 0);
    lv_label_set_text(label, text);
    lv_obj_center(label);
    if (zoom != 256) {
        lv_obj_set_style_transform_zoom(label, zoom, 0);
    }
}

/* 异步扫描期间只在文字真的变化时刷新标签，避免无意义重绘整块区域。 */
static void hs_label_set_text(lv_obj_t *label, const char *text)
{
    if (label == NULL || text == NULL) return;
    const char *old = lv_label_get_text(label);
    if (old != NULL && strcmp(old, text) == 0) return;
    lv_label_set_text(label, text);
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

/* 子页统一顶栏。默认与播放页一致：标题略下移、放大 130%，英文副标题紧随其下。 */
static void hs_header_at(const char *cn, const char *en, int title_y, int en_y)
{
    lv_obj_t *t = hs_label(s_parent, HS_COL_X, title_y, 330, cn,
                           harmonia_font_cjk(), s_pal.ink, LV_TEXT_ALIGN_LEFT);
    /* 子页标题在 16px 点阵字上放大 30%，用变换缩放避免再增加一份字库。 */
    lv_obj_set_style_transform_zoom(t, 416, 0);
    lv_obj_set_style_transform_pivot_x(t, 0, 0);
    lv_obj_set_style_transform_pivot_y(t, 0, 0);
    hs_label(s_parent, HS_COL_X + 1, en_y, 320, en, &lv_font_montserrat_14,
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

static void hs_header(const char *cn, const char *en)
{
    hs_header_at(cn, en, 13, 47);
}

/* 弹窗即将销毁时清掉列表引用，防止定时器轮询或点击回调触碰悬空对象。 */
static void hs_bt_scan_refs_clear(void)
{
    s_bt_scan_status = NULL;
    s_bt_scan_list = NULL;
    for (int i = 0; i < HS_BT_SCAN_MAX; ++i) {
        s_bt_scan_rows[i] = NULL;
        s_bt_scan_names[i] = NULL;
        s_bt_scan_rssi[i] = NULL;
    }
    s_bt_scan_wait_until = 0;
    s_bt_scan_last_poll = 0;
}

static void hs_modal_close(void)
{
    if (s_modal != NULL) {
        lv_obj_del(s_modal);
        s_modal = NULL;
    }
    s_modal_kind = HS_MODAL_NONE;
    hs_bt_scan_refs_clear();
    s_bt_delete_idx = -1;
    s_bt_delete_name[0] = '\0';
}

static lv_obj_t *hs_modal_begin(int w, int h, const char *title,
                                int title_zoom, int divider_y)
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
    lv_obj_t *title_label = hs_label(box, 18, 12, w - 36, title,
                                      harmonia_font_cjk(), s_pal.ink, LV_TEXT_ALIGN_LEFT);
    hs_zoom_from_origin(title_label, title_zoom);
    hs_rect(box, 0, divider_y, w, 1, s_pal.ink);
    return box;
}

static void hs_confirm_modal(hs_modal_t kind, const char *title,
                             const char *body, const char *ok_text)
{
    lv_obj_t *box = hs_modal_begin(HS_CONFIRM_W, HS_CONFIRM_H, title,
                                   HS_CONFIRM_ZOOM, 43);
    s_modal_kind = kind;
    lv_obj_t *body_label = hs_label(box, 22, 56, 320, body,
                                    harmonia_font_cjk(), s_pal.ink, LV_TEXT_ALIGN_LEFT);
    hs_zoom_from_origin(body_label, HS_CONFIRM_ZOOM);

    /* 两键等宽：总宽 360，左右各留 20，按钮组中心 = 弹窗中心 = 200。 */
    const int btn_y = 168;
    const int ok_x = (HS_CONFIRM_W + HS_CONFIRM_BTN_GAP) / 2;
    const int cancel_x = (HS_CONFIRM_W - (2 * HS_CONFIRM_BTN_W + HS_CONFIRM_BTN_GAP)) / 2;
    lv_obj_t *cancel = hs_clickable_rect(box, cancel_x, btn_y,
                                         HS_CONFIRM_BTN_W, HS_CONFIRM_BTN_H,
                                         ACT_MODAL_CANCEL, NULL);
    lv_obj_set_style_border_color(cancel, hs_col(s_pal.ink), 0);
    lv_obj_set_style_border_width(cancel, 1, 0);
    hs_button_label(cancel, "取消", HS_CONFIRM_ZOOM);

    lv_obj_t *ok = hs_clickable_rect(box, ok_x, btn_y,
                                     HS_CONFIRM_BTN_W, HS_CONFIRM_BTN_H,
                                     ACT_MODAL_CONFIRM, NULL);
    lv_obj_set_style_bg_color(ok, hs_col(s_pal.orange), 0);
    lv_obj_set_style_bg_opa(ok, LV_OPA_COVER, 0);
    hs_button_label(ok, ok_text, HS_CONFIRM_ZOOM);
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

static void hs_apply_sleep_idx(int idx)
{
    static const uint8_t options[] = { 0, 15, 30, 45, 60, 120 };
    const int n = (int)(sizeof(options) / sizeof(options[0]));
    if (idx < 0 || idx >= n) return;
    sleep_timer_set(options[idx]);
    char msg[48];
    if (options[idx] == 0u) {
        snprintf(msg, sizeof(msg), "睡眠定时 / 关闭");
    } else {
        snprintf(msg, sizeof(msg), "睡眠定时 / %u 分钟", (unsigned)options[idx]);
    }
    ui_toast_show(msg);
}

static void hs_apply_loop_idx(int idx)
{
    static const uint8_t values[] = { PLAYER_LOOP_ALL, PLAYER_LOOP_LIST, PLAYER_LOOP_SINGLE };
    if (idx < 0 || idx >= 3) return;
    player_controller_set_loop_mode((player_loop_mode_t)values[idx]);
    char msg[48];
    snprintf(msg, sizeof(msg), "循环模式 / %s", hs_loop_name(values[idx]));
    ui_toast_show(msg);
}

static void hs_apply_play_mode_idx(int idx)
{
    bool now = config_store_get_shuffle();
    bool want_random = (idx == 1);
    if (want_random) {
        if (!now) {
            player_controller_set_loop_mode(PLAYER_LOOP_ALL);
            player_controller_set_shuffle(true);
            config_store_set_shuffle(true);
        }
        ui_toast_show("播放模式 / 随机播放");
    } else {
        if (now) {
            player_controller_set_shuffle(false);
            config_store_set_shuffle(false);
        }
        ui_toast_show("播放模式 / 顺序播放");
    }
}

static void hs_apply_screen_off_idx(int idx)
{
    static const uint16_t options[] = { 15, 30, 60, 120, 300, 600 };
    const int n = (int)(sizeof(options) / sizeof(options[0]));
    if (idx < 0 || idx >= n) return;
    config_store_set_screen_off_s(options[idx]);
    char msg[48];
    char val[24];
    hs_screen_off_name(options[idx], val, sizeof(val));
    snprintf(msg, sizeof(msg), "屏幕超时 / %s", val);
    ui_toast_show(msg);
}

static void hs_apply_lyrics_off_idx(int idx)
{
    static const uint16_t options[] = { 60, 300, 600 };
    const int n = (int)(sizeof(options) / sizeof(options[0]));
    if (idx < 0 || idx >= n) return;
    config_store_set_lyrics_timeout_s(options[idx]);
    char msg[48];
    snprintf(msg, sizeof(msg), "歌词超时 / %u 分钟", (unsigned)(options[idx] / 60u));
    ui_toast_show(msg);
}

static void hs_apply_rotation_idx(int idx)
{
    static const uint16_t options[] = { 0, 90, 180, 270 };
    if (idx < 0 || idx >= 4) return;
    uint16_t deg = options[idx];
    if (!lvgl_port_set_display_rotation(deg)) {
        ui_toast_show("屏幕旋转失败");
        return;
    }
    config_store_set_display_rotation(deg);
    char msg[40];
    snprintf(msg, sizeof(msg), "旋转 / %s", hs_rotation_name(deg));
    ui_toast_show(msg);
}

static void hs_apply_sound_idx(int idx)
{
    if (idx < 0 || idx >= SOUND_PRESET_COUNT) return;
    if (sound_preset_apply((uint8_t)idx) != ESP_OK) {
        ui_toast_show("音效切换失败");
        return;
    }
    char msg[40];
    snprintf(msg, sizeof(msg), "音效 / %s", hs_sound_name((uint8_t)idx));
    ui_toast_show(msg);
}

static void hs_apply_filter_idx(int idx)
{
    if (idx < 0 || idx >= (int)AUDIO_FILTER_MAX) return;
    const audio_dac_filter_t nf = (audio_dac_filter_t)idx;
    if (audio_set_dac_filter(nf) != ESP_OK) {
        ui_toast_show("滤波器切换失败");
        return;
    }
    char msg[64];
    snprintf(msg, sizeof(msg), "滤波 / %s", audio_get_dac_filter_name(nf));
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

static void hs_apply_output_idx(int idx)
{
    if (idx == 2) {
        /* 直通仍保留单独的风险确认；取消时只弹窗关闭，输出模式不变。 */
        hs_confirm_modal(HS_MODAL_OUTPUT_DIRECT, "切换到直通输出？",
                         "直通模式仅用于外接音箱或高阻耳机。\n切换前请先调低音量，避免损伤听力或设备。",
                         "确定切换");
        return;
    }
    if (idx == 0) {
        /* 选择耳机时恢复上次记住的 0.5V/1.0V/1.73V 增益档。 */
        uint8_t gain = config_store_get_hp_gain();
        if (gain > 2u) gain = 0u;
        hs_apply_output_profile(gain);
    } else if (idx == 1) {
        /* 线路口固定满幅 1.73V，不改变记住的耳机增益。 */
        hs_apply_output_profile(3u);
    }
}

static void hs_apply_hp_gain_idx(int idx)
{
    uint8_t p = config_store_get_output_profile();
    if (p > 2u) {
        ui_toast_show("请先切换到耳机输出");
        return;
    }
    if (idx < 0 || idx > 2) return;
    esp_err_t err = audio_set_output_profile((uint8_t)idx);
    if (err != ESP_OK) {
        ui_toast_show("增益切换失败");
        return;
    }
    config_store_set_hp_gain((uint8_t)idx);
    /* 输出档位 0/1/2 同时代表耳机模式及对应增益，与底层 audio API 一致。 */
    config_store_set_output_profile((uint8_t)idx);
    char msg[40];
    snprintf(msg, sizeof(msg), "耳机增益 / %s", hs_hp_gain_name((uint8_t)idx));
    ui_toast_show(msg);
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
/* 通用单选列表：点击设置行后列出全部可选项，点中即直接生效                    */
/* ------------------------------------------------------------------------- */

static int hs_list_count(hs_list_kind_t kind)
{
    switch (kind) {
    case HS_LIST_LOOP: return 3;
    case HS_LIST_PLAY_MODE: return 2;
    case HS_LIST_SLEEP: return 6;
    case HS_LIST_OUTPUT: return 3;
    case HS_LIST_HP_GAIN: return 3;
    case HS_LIST_SOUND: return SOUND_PRESET_COUNT;
    case HS_LIST_FILTER: return (int)AUDIO_FILTER_MAX;
    case HS_LIST_SCREEN_OFF: return 6;
    case HS_LIST_LYRICS_OFF: return 3;
    case HS_LIST_ROTATE: return 4;
    case HS_LIST_THEME: return HS_THEME_COUNT;
    case HS_LIST_CLOCK: return HS_CLOCK_COUNT;
    case HS_LIST_TIME_FORMAT: return 2;
    default: return 0;
    }
}

static const char *hs_list_item(hs_list_kind_t kind, int idx)
{
    static const char *const loops[] = { "全部循环", "列表循环", "单曲循环" };
    static const char *const play_modes[] = { "顺序播放", "随机播放" };
    static const char *const sleeps[] = { "关", "15 分钟", "30 分钟", "45 分钟", "60 分钟", "120 分钟" };
    static const char *const outputs[] = { "耳机", "线路输出", "直通" };
    static const char *const sounds[] = { "原声", "流行", "古典" };
    static const char *const screen_offs[] = { "15 秒", "30 秒", "1 分钟", "2 分钟", "5 分钟", "10 分钟" };
    static const char *const lyric_offs[] = { "1 分钟", "5 分钟", "10 分钟" };
    static const char *const rotations[] = { "不旋转", "90°", "180°", "270°" };
    static const char *const time_formats[] = { "24 小时制", "12 小时制" };
    if (idx < 0 || idx >= hs_list_count(kind)) return "";
    switch (kind) {
    case HS_LIST_LOOP: return loops[idx];
    case HS_LIST_PLAY_MODE: return play_modes[idx];
    case HS_LIST_SLEEP: return sleeps[idx];
    case HS_LIST_OUTPUT: return outputs[idx];
    case HS_LIST_HP_GAIN: return hs_hp_gain_name((uint8_t)idx);
    case HS_LIST_SOUND: return sounds[idx];
    case HS_LIST_FILTER: return audio_get_dac_filter_name((audio_dac_filter_t)idx);
    case HS_LIST_SCREEN_OFF: return screen_offs[idx];
    case HS_LIST_LYRICS_OFF: return lyric_offs[idx];
    case HS_LIST_ROTATE: return rotations[idx];
    case HS_LIST_THEME: return k_theme_names[idx];
    case HS_LIST_CLOCK: return k_clock_names[idx];
    case HS_LIST_TIME_FORMAT: return time_formats[idx];
    default: return "";
    }
}

static int hs_list_current(hs_list_kind_t kind)
{
    switch (kind) {
    case HS_LIST_LOOP: {
        uint8_t cur = config_store_get_loop_mode();
        if (cur == PLAYER_LOOP_ALL) return 0;
        if (cur == PLAYER_LOOP_LIST) return 1;
        if (cur == PLAYER_LOOP_SINGLE) return 2;
        return 1;
    }
    case HS_LIST_PLAY_MODE: return config_store_get_shuffle() ? 1 : 0;
    case HS_LIST_SLEEP: {
        if (!sleep_timer_is_active()) return 0;
        uint32_t m = sleep_timer_get_minutes();
        if (m == 15u) return 1;
        if (m == 30u) return 2;
        if (m == 45u) return 3;
        if (m == 60u) return 4;
        if (m == 120u) return 5;
        return -1;
    }
    case HS_LIST_OUTPUT: {
        uint8_t p = config_store_get_output_profile();
        if (p <= 2u) return 0;
        if (p == 3u) return 1;
        if (p == 4u) return 2;
        return -1;
    }
    case HS_LIST_HP_GAIN: {
        uint8_t g = config_store_get_hp_gain();
        return g <= 2u ? (int)g : 0;
    }
    case HS_LIST_SOUND: {
        uint8_t s = config_store_get_sound_preset();
        return s < SOUND_PRESET_COUNT ? (int)s : 0;
    }
    case HS_LIST_FILTER: {
        const audio_dac_filter_t f = audio_get_dac_filter();
        return (unsigned)f < (unsigned)AUDIO_FILTER_MAX ? (int)f : 0;
    }
    case HS_LIST_SCREEN_OFF: {
        static const uint16_t values[] = { 15, 30, 60, 120, 300, 600 };
        uint32_t cur = config_store_get_screen_off_s();
        for (int i = 0; i < 6; ++i) if (values[i] == cur) return i;
        return -1;
    }
    case HS_LIST_LYRICS_OFF: {
        static const uint16_t values[] = { 60, 300, 600 };
        uint32_t cur = config_store_get_lyrics_timeout_s();
        for (int i = 0; i < 3; ++i) if (values[i] == cur) return i;
        return -1;
    }
    case HS_LIST_ROTATE: {
        uint16_t deg = config_store_get_display_rotation();
        if (deg == 90u) return 1;
        if (deg == 180u) return 2;
        if (deg == 270u) return 3;
        return deg == 0u ? 0 : -1;
    }
    case HS_LIST_THEME: return (int)s_theme_idx;
    case HS_LIST_CLOCK: return (int)watchface_get_style();
    case HS_LIST_TIME_FORMAT: return config_store_get_time_24h() ? 0 : 1;
    default: return -1;
    }
}

static void hs_show_option_list(hs_list_kind_t kind, const char *title)
{
    const int count = hs_list_count(kind);
    if (count <= 0) return;
    const int w = 380;
    const int h = 54 + count * 46;
    lv_obj_t *box = hs_modal_begin(w, h, title, 256, 40);
    s_modal_kind = HS_MODAL_OPTION_LIST;
    s_list_kind = kind;
    const int cur = hs_list_current(kind);
    for (int i = 0; i < count; ++i) {
        int y = 46 + i * 46;
        lv_obj_t *item = hs_clickable_rect(box, 10, y, w - 20, 44,
                                           ACT_LIST_ITEM + i, NULL);
        lv_obj_t *lbl = hs_label(item, 10, 11, w - 40, hs_list_item(kind, i), harmonia_font_cjk(),
                                 (i == cur) ? s_pal.orange : s_pal.ink, LV_TEXT_ALIGN_LEFT);
        /* 选项同样采用 16px→24px（+50%）缩放；当前项只用橙色标识，不额外加文字。 */
        lv_obj_set_style_transform_zoom(lbl, 384, 0);
        lv_obj_set_style_transform_pivot_x(lbl, 0, 0);
        lv_obj_set_style_transform_pivot_y(lbl, 0, 0);
        hs_rect(box, 16, y + 44, w - 32, 1, s_pal.secondary);
    }
}

static void hs_list_apply(hs_list_kind_t kind, int idx)
{
    if (idx < 0 || idx >= hs_list_count(kind)) return;
    switch (kind) {
    case HS_LIST_LOOP: hs_apply_loop_idx(idx); break;
    case HS_LIST_PLAY_MODE: hs_apply_play_mode_idx(idx); break;
    case HS_LIST_SLEEP: hs_apply_sleep_idx(idx); break;
    case HS_LIST_OUTPUT: hs_apply_output_idx(idx); break;
    case HS_LIST_HP_GAIN: hs_apply_hp_gain_idx(idx); break;
    case HS_LIST_SOUND: hs_apply_sound_idx(idx); break;
    case HS_LIST_FILTER: hs_apply_filter_idx(idx); break;
    case HS_LIST_SCREEN_OFF: hs_apply_screen_off_idx(idx); break;
    case HS_LIST_LYRICS_OFF: hs_apply_lyrics_off_idx(idx); break;
    case HS_LIST_ROTATE: hs_apply_rotation_idx(idx); break;
    case HS_LIST_THEME: {
        uint8_t next = (uint8_t)idx;
        bool changed = (next != s_theme_idx);
        s_theme_idx = next;
        config_store_set_ui_theme(s_theme_idx);
        harmonia_theme_reload();
        if (changed) {
            ui_toast_show("正在应用主题…");
            s_theme_restart_pending = true;
            s_theme_restart_at = lv_tick_get() + 450u;
        } else {
            ui_toast_show(k_theme_names[s_theme_idx]);
        }
        break;
    }
    case HS_LIST_CLOCK:
        config_store_set_clock_style_v2((uint8_t)idx);
        watchface_set_style((uint8_t)idx);
        ui_toast_show(k_clock_names[idx]);
        break;
    case HS_LIST_TIME_FORMAT: {
        bool h24 = (idx == 0);
        config_store_set_time_24h(h24);
        ui_toast_show(h24 ? "时间格式 / 24 小时制" : "时间格式 / 12 小时制");
        break;
    }
    default: break;
    }
}

/* ------------------------------------------------------------------------- */
/* 页面：播放                                                                 */
/* ------------------------------------------------------------------------- */

static lv_obj_t *hs_row_text(int y, int h, const char *name, const char *value, int action)
{
    lv_obj_t *row = hs_clickable_rect(s_parent, 0, y, HS_W, h, action, NULL);
    lv_obj_t *name_lbl = hs_label(row, 20, (h - 30) / 2, 190, name,
                                  harmonia_font_cjk(), s_pal.ink, LV_TEXT_ALIGN_LEFT);
    hs_scale_item_label(name_lbl, false);
    lv_obj_t *value_lbl = hs_label(row, 186, (h - 30) / 2, 250, value,
                                   harmonia_font_cjk(), s_pal.ink, LV_TEXT_ALIGN_RIGHT);
    hs_scale_item_label(value_lbl, true);
    hs_rect(s_parent, HS_COL_X, y + h - 1, HS_W - 2 * HS_COL_X, 1, s_pal.secondary);
    return value_lbl;
}

static void hs_toggle_row(int y, int h, const char *name, bool on, int action)
{
    lv_obj_t *row = hs_clickable_rect(s_parent, 0, y, HS_W, h, action, NULL);
    lv_obj_t *name_lbl = hs_label(row, 20, (h - 30) / 2, 240, name,
                                  harmonia_font_cjk(), s_pal.ink, LV_TEXT_ALIGN_LEFT);
    hs_scale_item_label(name_lbl, false);
    /* 只用开关本身表达状态：橙底白块=开，空心墨线+墨块=关。 */
    harmonia_toggle_create(row, HS_RIGHT_X - HARMONIA_TOGGLE_WIDTH,
                           (h - HARMONIA_TOGGLE_HEIGHT) / 2, on);
    hs_rect(s_parent, HS_COL_X, y + h - 1, HS_W - 2 * HS_COL_X, 1, s_pal.secondary);
}

static void hs_build_playback(void)
{
    /* 播放页标题行比其余子页更紧凑，并略向下移；实测字墨从 y=10..54 调到 16..56。 */
    hs_header_at("播放", "PLAYBACK", 13, 47);
    char buf[32];
    hs_row_text(88, 54, "循环模式", hs_loop_name(config_store_get_loop_mode()), ACT_PLAY_LOOP);
    hs_row_text(142, 54, "播放模式", config_store_get_shuffle() ? "随机播放" : "顺序播放", ACT_PLAY_MODE);
    hs_sleep_name(buf, sizeof(buf));
    /* “确定性随机”设置项已删除；睡眠定时上移补位，行距保持 54px。 */
    hs_row_text(196, 54, "睡眠定时", buf, ACT_PLAY_SLEEP);
    /* 最下面新增扫描曲库入口；开机自动扫描开关保持不变，这里只做手动触发。 */
    hs_row_text(250, 54, "扫描曲库", "重启后生效", ACT_PLAY_RESCAN);
}

/* ------------------------------------------------------------------------- */
/* 扫描曲库（确认后：停播放 → 删卡上缓存 → 重启，开机自动重扫）               */
/* ------------------------------------------------------------------------- */

/* 重扫任务参数与旧设置菜单「立即重新扫描」一致：含 mp3_player_stop 的等待
   （解码任务退出、释放文件句柄/I2S，最多 1s），放独立任务执行避免阻塞 LVGL；
   栈放 PSRAM——触发时内部 RAM 最大连续块通常不足 8KB。 */
#define HS_RESCAN_TASK_STACK (4 * 1024)
#define HS_RESCAN_TASK_PRIO  6
#define HS_RESCAN_TASK_CORE  1

/* 释放"重扫前可丢"的任务：马上 esp_restart，这些任务不再有意义，
   顺带避免重扫过程中被误触发（睡眠定时到点渐降等）。 */
static void hs_rescan_release_tasks(void)
{
    now_playing_release_cover_task();
    sleep_timer_release_task();
}

static void hs_rescan_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "=== rescan: delete playlist cache file, then restart ===");

    /* 1. 挂起 LVGL：各刷新逻辑都在 LVGL 任务上下文读 playlist 指针，
          不先挂起的话指针清空后它们会访问空指针。 */
    lvgl_port_suspend();
    /* 2. 停播放 + 清空播放列表指针 */
    player_controller_deinit();
    /* 3. 删除卡上缓存文件（只删 /sdcard/.ecov/pldata.bin） */
    esp_err_t ret = playlist_store_invalidate();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "delete cache file failed: %s (写保护卡/卡满?)",
                 esp_err_to_name(ret));
        lvgl_port_resume();
        if (lvgl_port_lock(1000)) {
            ui_toast_show_ms("删除缓存失败，请检查存储卡", 3000);
            lvgl_port_unlock();
        }
        /* PSRAM 栈任务：必须用 task_psram_delete_self */
        task_psram_delete_self();
        return;
    }
    /* 4. 等日志刷出后重启，由 boot_flow 重新扫描并生成新的缓存文件 */
    ESP_LOGI(TAG, "cache file deleted, restarting to rescan");
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_restart();
    task_psram_delete_self();   /* 理论不可达 */
}

static void hs_rescan_confirm(void)
{
    hs_rescan_release_tasks();
    if (task_create_psram_stack(hs_rescan_task, "rescan",
                                HS_RESCAN_TASK_STACK, NULL,
                                HS_RESCAN_TASK_PRIO, NULL,
                                HS_RESCAN_TASK_CORE) != pdPASS) {
        ESP_LOGE(TAG, "create rescan task failed (internal free=%u, largest=%u)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        ui_toast_show("内存不足，无法开始扫描");
    }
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
    hs_row_text(217, 44, "过采样滤波", audio_get_dac_filter_name(audio_get_dac_filter()),
                ACT_AUDIO_FILTER);
    hs_toggle_row(261, 44, "解除音量限制", config_store_get_volume_unlock(), ACT_AUDIO_UNLOCK);

    /*
     * 音色说明完整写入五档听感与适合曲风。说明区相对“解除音量限制”行的
     * 底部分隔线（y=304）留出 11px 呼吸空间，其余区域做成独立纵向滚动视口。
     * 这里把 90% 缩放放在滚动容器上：这样 LVGL 滚动范围、命中区和滚动条
     * 都在同一坐标系中计算；容器逻辑尺寸按 230/256 反算，可见宽度仍为 438。
     */
    const int note_x = 16;
    const int note_y = 315;
    const int note_w = 438;
    const int note_h = 140;
    const int note_layout_w = (note_w * 256 + HS_NOTE90_ZOOM - 1) / HS_NOTE90_ZOOM;
    const int note_layout_h = (note_h * 256 + HS_NOTE90_ZOOM - 1) / HS_NOTE90_ZOOM;
    lv_obj_t *note = lv_obj_create(s_parent);
    lv_obj_remove_style_all(note);
    lv_obj_set_pos(note, note_x, note_y);
    lv_obj_set_size(note, note_layout_w, note_layout_h);
    lv_obj_set_style_bg_opa(note, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(note, 0, 0);
    lv_obj_set_style_radius(note, 0, 0);
    lv_obj_set_style_pad_all(note, 0, 0);
    lv_obj_add_flag(note, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(note, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(note, LV_SCROLLBAR_MODE_ON);
    lv_obj_set_style_width(note, 4, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(note, 0, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(note, hs_col(s_pal.orange), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(note, LV_OPA_COVER, LV_PART_SCROLLBAR);
    lv_obj_set_style_transform_zoom(note, HS_NOTE90_ZOOM, 0);
    lv_obj_set_style_transform_pivot_x(note, 0, 0);
    lv_obj_set_style_transform_pivot_y(note, 0, 0);

    /* 右侧预留约 12 个逻辑像素给滚动条，正文不会压到指示条上。 */
    lv_obj_t *text = hs_label(note, 0, 0, note_layout_w - 12,
        "直通/1.73V增益仅限外接音箱或高阻耳机。\n"
        "陡峭/线性相位：声场规整、结像清晰。适合大编制交响乐、室内乐、原声录音。\n"
        "缓降/线性相位：自然柔和、线条顺滑。适合轻音乐、爵士乐、乡村音乐、木吉他弹唱。\n"
        "缓降/最小相位：人声温润、氛围感强。适合流行人声、R&B、民谣、老歌。\n"
        "陡峭/最小相位：瞬态凌厉、低频紧实。适合摇滚、电子舞曲、嘻哈、金属乐。\n"
        "无过采样：极度顺滑、极具模拟韵味。适合爵士人声、蓝调、黑胶转制音源、\n"
        "复古老录音。",
        harmonia_font_content(), s_pal.ink, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_text_line_space(text, 0, 0);
}

/* ------------------------------------------------------------------------- */
/* 页面：蓝牙                                                                  */
/* ------------------------------------------------------------------------- */

static void hs_refresh_bt_state(bool force)
{
    if (s_bt_state_toggle == NULL) {
        return;
    }
    bool on = bt_service_is_enabled();
    if (!force && s_bt_shown_on == (int)on) {
        return;
    }
    s_bt_shown_on = (int)on;
    harmonia_toggle_set_state(s_bt_state_toggle, on);
}

static const char *hs_codec_pref_name(uint8_t pref)
{
    switch (pref) {
    case BT_CODEC_PREF_LDAC: return "LDAC";
    case BT_CODEC_PREF_AAC:  return "AAC";
    case BT_CODEC_PREF_SBC:  return "SBC";
    default:                 return "自动";
    }
}

static const char *hs_codec_type_name(uint8_t type)
{
    switch (type) {
    case BT_A2DP_CODEC_LDAC: return "LDAC";
    case BT_A2DP_CODEC_AAC:  return "AAC";
    case BT_A2DP_CODEC_SBC:  return "SBC";
    default:                 return "";
    }
}

static const char *hs_ldac_quality_name(uint8_t q)
{
    switch (q) {
    case BT_LDAC_QUALITY_HQ: return "音质优先 990k";
    case BT_LDAC_QUALITY_MQ: return "连接优先 330k";
    default:                 return "标准 660k";
    }
}

/* 底部编码说明：连接设备后显示「当前编码」与「LDAC 音质」，
   未连接时整体隐藏（对象存在与否随页面重建，见 hs_build_bluetooth）。 */
static void hs_bt_note_update(void)
{
    if (s_bt_note == NULL) {
        return;
    }
    char text[96];
    text[0] = '\0';
    if (bt_service_is_connected()) {
        bt_a2dp_codec_info_t ci;
        memset(&ci, 0, sizeof(ci));
        if (bt_service_codec_info(&ci) && ci.type != BT_A2DP_CODEC_NONE) {
            char cb[48];
            if (ci.bitrate >= 1000) {
                snprintf(cb, sizeof(cb), "%s %u kbps", hs_codec_type_name(ci.type),
                         (unsigned)((ci.bitrate + 500u) / 1000u));
            } else {
                snprintf(cb, sizeof(cb), "%s", hs_codec_type_name(ci.type));
            }
            uint8_t pref = bt_service_get_codec_pref();
            const char *q = (pref == BT_CODEC_PREF_AUTO || pref == BT_CODEC_PREF_LDAC)
                                ? hs_ldac_quality_name(bt_service_get_ldac_quality())
                                : "未启用";
            snprintf(text, sizeof(text), "当前编码：%s\nLDAC 音质：%s", cb, q);
        }
    }
    if (text[0] == '\0') {
        if (s_bt_note_last[0] != '\0') {
            s_bt_note_last[0] = '\0';
            lv_obj_add_flag(s_bt_note, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    if (strcmp(s_bt_note_last, text) == 0) {
        return;
    }
    snprintf(s_bt_note_last, sizeof(s_bt_note_last), "%s", text);
    hs_label_set_text(s_bt_note, text);
    lv_obj_remove_flag(s_bt_note, LV_OBJ_FLAG_HIDDEN);
}

static void hs_build_bluetooth(void)
{
    hs_header("蓝牙", "BLUETOOTH");
    lv_obj_t *row = hs_clickable_rect(s_parent, 0, 88, HS_W, 56, ACT_BT_TOGGLE, NULL);
    lv_obj_t *bt_name = hs_label(row, 20, 13, 230, "蓝牙开关",
                                 harmonia_font_cjk(), s_pal.ink, LV_TEXT_ALIGN_LEFT);
    hs_scale_item_label(bt_name, false);
    s_bt_state_toggle = harmonia_toggle_create(row, HS_RIGHT_X - HARMONIA_TOGGLE_WIDTH,
                                                (56 - HARMONIA_TOGGLE_HEIGHT) / 2, bt_service_is_enabled());
    s_bt_shown_on = -1;
    hs_refresh_bt_state(true);
    hs_rect(s_parent, HS_COL_X, 143, HS_W - 2 * HS_COL_X, 1, s_pal.secondary);

    int count = bt_store_count();
    char val[48];
    snprintf(val, sizeof(val), "%d 台设备  >", count);
    s_bt_pair_shown = count;

    s_bt_codec_value = NULL;
    s_bt_note = NULL;
    s_bt_note_last[0] = '\0';

    if (bt_service_is_enabled()) {
        /* 蓝牙编码：开关下方，蓝牙开启后才显示；点击循环 自动 → LDAC → AAC → SBC */
        s_bt_codec_value = hs_row_text(144, 54, "蓝牙编码",
                                       hs_codec_pref_name(bt_service_get_codec_pref()),
                                       ACT_BT_CODEC);
        s_bt_pair_value = hs_row_text(198, 54, "配对设备", val, ACT_BT_LIST);
        hs_row_text(252, 54, "搜索设备", "搜索  >", ACT_BT_SEARCH);
        /* 底部说明区：与音频输出页说明相同的 90% 缩放说明字；连接设备后显示 */
        s_bt_note = hs_note90(16, 316, 438, "", s_pal.ink);
        lv_obj_add_flag(s_bt_note, LV_OBJ_FLAG_HIDDEN);
        hs_bt_note_update();
    } else {
        s_bt_pair_value = hs_row_text(144, 54, "配对设备", val, ACT_BT_LIST);
    }
}

static void hs_show_bt_list(void)
{
    int count = bt_store_count();
    if (count < 0) count = 0;
    if (count > BT_STORE_MAX_DEVICES) count = BT_STORE_MAX_DEVICES;
    const int list_h = (count > 0) ? count * HS_BT_LIST_ROW_H : 56;
    const int h = 56 + list_h + 24 + HS_CONFIRM_BTN_H + 16;
    lv_obj_t *box = hs_modal_begin(HS_BT_LIST_W, h, "已配对设备",
                                   HS_BT_LIST_ZOOM, 50);
    s_modal_kind = HS_MODAL_BT_LIST;
    if (count == 0) {
        lv_obj_t *empty = hs_label(box, 20, 70, 360, "暂无已配对设备",
                                    harmonia_font_cjk(), s_pal.mid_grey, LV_TEXT_ALIGN_LEFT);
        hs_zoom_from_origin(empty, HS_BT_LIST_ZOOM);
    } else {
        for (int i = 0; i < count; ++i) {
            bt_device_t dev;
            memset(&dev, 0, sizeof(dev));
            if (!bt_store_get(i, &dev)) continue;
            const int y = 56 + i * HS_BT_LIST_ROW_H;
            const int del_w = 86;
            const int del_x = HS_BT_LIST_W - 16 - del_w;
            /* 左侧整块仍用于回连，右侧独立「删除」触控区避免误连。 */
            lv_obj_t *item = hs_clickable_rect(box, 12, y + 2, del_x - 20, 52,
                                               ACT_BT_DEVICE + i, NULL);
            lv_obj_t *name = hs_label(item, 8, 13, 180,
                                      dev.name[0] ? dev.name : "未命名设备",
                                      harmonia_font_cjk(), s_pal.ink, LV_TEXT_ALIGN_LEFT);
            /* 固定单行高度，超长设备名用省略号截断，不能换行压到下一条设备。 */
            lv_obj_set_height(name, 30);
            lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
            hs_zoom_from_origin(name, HS_BT_LIST_ZOOM);

            lv_obj_t *del = hs_clickable_rect(box, del_x, y + 4, del_w,
                                              HS_CONFIRM_BTN_H,
                                              ACT_BT_DELETE + i, NULL);
            lv_obj_set_style_border_color(del, hs_col(s_pal.ink), 0);
            lv_obj_set_style_border_width(del, 1, 0);
            hs_button_label(del, "删除", HS_BT_LIST_ZOOM);
            hs_rect(box, 16, y + HS_BT_LIST_ROW_H, HS_BT_LIST_W - 32, 1,
                    s_pal.secondary);
        }
    }
    lv_obj_t *close = hs_clickable_rect(box, 20, h - 16 - HS_CONFIRM_BTN_H,
                                        HS_BT_LIST_W - 40, HS_CONFIRM_BTN_H,
                                        ACT_MODAL_CANCEL, NULL);
    lv_obj_set_style_border_color(close, hs_col(s_pal.ink), 0);
    lv_obj_set_style_border_width(close, 1, 0);
    hs_button_label(close, "关闭", HS_BT_LIST_ZOOM);
}

/* 轮询蓝牙扫描状态；只在弹窗仍打开时操作对象，避免快速关闭/重建后的悬空访问。 */
static void hs_bt_scan_update(bool force)
{
    if (s_modal_kind != HS_MODAL_BT_SCAN || s_bt_scan_status == NULL) {
        return;
    }
    uint32_t now = lv_tick_get();
    if (!force && (uint32_t)(now - s_bt_scan_last_poll) < 200u) {
        return;
    }
    s_bt_scan_last_poll = now;

    bool enabled = bt_service_is_enabled();
    bool powered_on = enabled && bt_service_power_state() == BT_SVC_POWER_ON;
    bool waiting = (int32_t)(s_bt_scan_wait_until - now) > 0;
    int count = 0;
    char status[80];

    if (!enabled) {
        snprintf(status, sizeof(status), "蓝牙已关闭");
    } else if (!powered_on) {
        /* 扫描命令可能还在蓝牙任务队列中，先把启动阶段与“没有设备”区分开。 */
        snprintf(status, sizeof(status), "正在启动蓝牙…");
    } else if (waiting) {
        snprintf(status, sizeof(status), "正在搜索…（已发现 0 个）");
    } else {
        count = bt_service_scan_count();
        if (count < 0) count = 0;
        if (count > HS_BT_SCAN_MAX) count = HS_BT_SCAN_MAX;
        if (bt_service_scan_active()) {
            snprintf(status, sizeof(status), "正在搜索…（已发现 %d 个）", count);
        } else if (count == 0) {
            snprintf(status, sizeof(status), "未发现设备，请让耳机进入配对模式");
        } else {
            snprintf(status, sizeof(status), "搜索完成，共 %d 个设备", count);
        }
    }
    hs_label_set_text(s_bt_scan_status, status);

    for (int i = 0; i < HS_BT_SCAN_MAX; ++i) {
        lv_obj_t *row = s_bt_scan_rows[i];
        if (row == NULL) continue;

        bt_scan_result_t result;
        memset(&result, 0, sizeof(result));
        bool show = powered_on && !waiting && count > 0 && i < count &&
                    bt_service_scan_get(i, &result);
        if (show) {
            hs_label_set_text(s_bt_scan_names[i],
                              result.name[0] != '\0' ? result.name : "未知设备");
            char rssi[20] = "";
            if (result.rssi > -128) {
                snprintf(rssi, sizeof(rssi), "%d dBm", result.rssi);
            }
            hs_label_set_text(s_bt_scan_rssi[i], rssi);
            lv_obj_remove_flag(row, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

/* 开始或重启一次扫描，并给异步启动留出短暂的空列表过渡期。 */
static void hs_bt_scan_restart(void)
{
    s_bt_scan_wait_until = lv_tick_get() + HS_BT_SCAN_PENDING_MS;
    s_bt_scan_last_poll = 0;
    bt_service_scan_start();
    hs_bt_scan_update(true);
}

static void hs_show_bt_scan(void)
{
    if (!bt_service_is_enabled()) {
        ui_toast_show("请先开启蓝牙");
        return;
    }

    const int w = 380;
    const int h = 418;
    const int list_w = w - 24;
    const int row_w = list_w - 4;
    lv_obj_t *box = hs_modal_begin(w, h, "搜索设备", 256, 40);
    s_modal_kind = HS_MODAL_BT_SCAN;
    s_bt_scan_status = hs_label(box, 18, 50, w - 36, "正在搜索…（已发现 0 个）",
                                harmonia_font_cjk(), s_pal.ink, LV_TEXT_ALIGN_LEFT);

    lv_obj_t *list = lv_obj_create(box);
    lv_obj_remove_style_all(list);
    lv_obj_set_pos(list, 12, 78);
    lv_obj_set_size(list, list_w, 276);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_all(list, 0, 0);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    s_bt_scan_list = list;

    /* 预先建好 16 行，扫描期间只改文字与显隐，保证列表滚动位置稳定。 */
    for (int i = 0; i < HS_BT_SCAN_MAX; ++i) {
        lv_obj_t *row = hs_clickable_rect(list, 2, i * 46, row_w, 44,
                                          ACT_BT_SCAN_DEVICE + i, NULL);
        s_bt_scan_rows[i] = row;
        lv_obj_t *name = hs_label(row, 8, 10, row_w - 120, "未知设备",
                                  harmonia_font_cjk(), s_pal.ink, LV_TEXT_ALIGN_LEFT);
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
        s_bt_scan_names[i] = name;
        s_bt_scan_rssi[i] = hs_label(row, row_w - 104, 13, 96, "",
                                     &lv_font_montserrat_14, s_pal.mid_grey,
                                     LV_TEXT_ALIGN_RIGHT);
        hs_rect(row, 8, 43, row_w - 16, 1, s_pal.secondary);
        lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
    }

    const int btn_y = h - 52;
    lv_obj_t *close = hs_clickable_rect(box, 16, btn_y, 166, 38, ACT_MODAL_CANCEL, NULL);
    lv_obj_set_style_border_color(close, hs_col(s_pal.ink), 0);
    lv_obj_set_style_border_width(close, 1, 0);
    lv_obj_t *cl = lv_label_create(close);
    lv_obj_remove_style_all(cl);
    lv_obj_set_size(cl, 166, 24);
    lv_obj_set_pos(cl, 0, 7);
    lv_obj_set_style_text_font(cl, harmonia_font_cjk(), 0);
    lv_obj_set_style_text_color(cl, hs_col(s_pal.ink), 0);
    lv_obj_set_style_text_align(cl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(cl, "关闭");

    lv_obj_t *again = hs_clickable_rect(box, 198, btn_y, 166, 38, ACT_BT_RESCAN, NULL);
    lv_obj_set_style_bg_color(again, hs_col(s_pal.orange), 0);
    lv_obj_set_style_bg_opa(again, LV_OPA_COVER, 0);
    lv_obj_t *al = lv_label_create(again);
    lv_obj_remove_style_all(al);
    lv_obj_set_size(al, 166, 24);
    lv_obj_set_pos(al, 0, 7);
    lv_obj_set_style_text_font(al, harmonia_font_cjk(), 0);
    lv_obj_set_style_text_color(al, hs_col(s_pal.ink), 0);
    lv_obj_set_style_text_align(al, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(al, "重新搜索");

    hs_bt_scan_restart();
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
    lv_obj_t *charge_name = hs_label(row_charge, 20, 12, 190, "当前充电状态", harmonia_font_cjk(),
                                     s_pal.ink, LV_TEXT_ALIGN_LEFT);
    hs_scale_item_label(charge_name, false);
    s_power_charge_text = hs_label(row_charge, 186, 12, 250, "…", harmonia_font_cjk(),
                                   s_pal.ink, LV_TEXT_ALIGN_RIGHT);
    hs_scale_item_label(s_power_charge_text, true);
    hs_rect(s_parent, HS_COL_X, 141, HS_W - 2 * HS_COL_X, 1, s_pal.secondary);
    lv_obj_t *row_volt = hs_hit(s_parent, 0, 142, HS_W, 54, -1, NULL);
    lv_obj_t *volt_name = hs_label(row_volt, 20, 12, 190, "电池电压", harmonia_font_cjk(),
                                   s_pal.ink, LV_TEXT_ALIGN_LEFT);
    hs_scale_item_label(volt_name, false);
    s_power_voltage_text = hs_label(row_volt, 186, 16, 250, "", harmonia_font_cjk(),
                                    s_pal.ink, LV_TEXT_ALIGN_RIGHT);
    lv_obj_set_y(s_power_voltage_text, 12);
    hs_scale_item_label(s_power_voltage_text, true);
    hs_rect(s_parent, HS_COL_X, 195, HS_W - 2 * HS_COL_X, 1, s_pal.secondary);
    s_power_last_ms = 0;
    hs_refresh_power_values(true);
    hs_toggle_row(196, 54, "电池健康保护", config_store_get_batt_care(), ACT_POWER_CARE);
    if (config_store_get_batt_care()) {
        /* 开启提示与音频输出页说明同为 24px 全字库的 90% 缩放。 */
        hs_note90_label(s_parent, 20, 276, 420,
                        "电池健康保护已开启：电量较高时将限制继续充电，\n"
                        "以延缓电池老化。充电上限由电池管理硬件统一执行。",
                        s_pal.mid_grey);
    }
}

/* ------------------------------------------------------------------------- */
/* 页面：主题·时钟                                                             */
/* ------------------------------------------------------------------------- */

static void hs_show_theme_list(void)
{
    hs_show_option_list(HS_LIST_THEME, "切换主题");
}

static void hs_show_clock_list(void)
{
    hs_show_option_list(HS_LIST_CLOCK, "待机时钟风格");
}

static void hs_build_theme(void)
{
    hs_header("主题·时钟", "THEME / CLOCK");
    hs_row_text(88, 54, "切换主题", k_theme_names[s_theme_idx], ACT_THEME_SELECT);
    uint8_t clock_style = watchface_get_style();
    if (clock_style >= WATCHFACE_STYLE_COUNT) clock_style = WATCHFACE_STYLE_STANDBY;
    hs_row_text(142, 54, "待机时钟风格", k_clock_names[clock_style],
                ACT_CLOCK_SELECT);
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
    hs_note90(20, 270, 430,
              "飞地模式提供 USB 声卡 / USB 传歌等独立功能。\n"
              "进入前会保存播放进度并关闭音频输出。",
              s_pal.ink);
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
    hs_note90(20, 333, 430,
              "Harmonia Player\n开放、专注音乐播放的播放器固件。",
              s_pal.ink);
}

/* ------------------------------------------------------------------------- */
/* 页面：日期时间                                                              */
/* ------------------------------------------------------------------------- */

static void hs_refresh_time_values(bool force)
{
    if (s_time_date_text == NULL || s_time_clock_text == NULL ||
        s_time_tz_text == NULL || s_time_fmt_text == NULL) {
        return;
    }
    uint32_t now = lv_tick_get();
    if (!force && (uint32_t)(now - s_time_last_ms) < 1000u) {
        return;
    }
    s_time_last_ms = now;

    rtc_time_t t;
    memset(&t, 0, sizeof(t));
    bool ok = rtc_is_ready() && rtc_get_time(&t) == ESP_OK && rtc_time_is_sane(&t);
    char buf[24];
    if (ok) {
        time_date_format_date(&t, buf, sizeof(buf));
    } else {
        snprintf(buf, sizeof(buf), "---- -- --");
    }
    lv_label_set_text(s_time_date_text, buf);
    if (ok) {
        time_date_format_time(&t, buf, sizeof(buf));
    } else {
        snprintf(buf, sizeof(buf), "--:--:--");
    }
    lv_label_set_text(s_time_clock_text, buf);
    time_date_format_tz(config_store_get_tz_offset_min(), buf, sizeof(buf));
    lv_label_set_text(s_time_tz_text, buf);
    lv_label_set_text(s_time_fmt_text,
                      config_store_get_time_24h() ? "24 小时制" : "12 小时制");
}

static lv_obj_t *hs_time_row(int y, const char *name, int action, lv_obj_t **value_out)
{
    lv_obj_t *row = hs_clickable_rect(s_parent, 0, y, HS_W, 54, action, NULL);
    lv_obj_t *name_lbl = hs_label(row, 20, 12, 150, name, harmonia_font_cjk(),
                                  s_pal.ink, LV_TEXT_ALIGN_LEFT);
    hs_scale_item_label(name_lbl, false);
    lv_obj_t *value_lbl = hs_label(row, 160, 12, 276, "--", harmonia_font_cjk(),
                                   s_pal.ink, LV_TEXT_ALIGN_RIGHT);
    /* 此页右值列宽 276px，缩放锚点随之放在右边缘。 */
    lv_obj_set_style_transform_zoom(value_lbl, 384, 0);
    lv_obj_set_style_transform_pivot_x(value_lbl, 276, 0);
    lv_obj_set_style_transform_pivot_y(value_lbl, 0, 0);
    *value_out = value_lbl;
    hs_rect(s_parent, HS_COL_X, y + 53, HS_W - 2 * HS_COL_X, 1, s_pal.secondary);
    return row;
}

static void hs_build_time(void)
{
    hs_header("日期时间", "DATE / TIME");
    hs_time_row(88, "日期设置", ACT_TIME_DATE, &s_time_date_text);
    hs_time_row(142, "时间设置", ACT_TIME_TIME, &s_time_clock_text);
    hs_time_row(196, "时区设置", ACT_TIME_TZ, &s_time_tz_text);
    hs_time_row(250, "时间格式", ACT_TIME_FORMAT, &s_time_fmt_text);
    s_time_last_ms = 0;
    hs_refresh_time_values(true);
}

/* ------------------------------------------------------------------------- */
/* 根九宫格                                                                    */
/* ------------------------------------------------------------------------- */

static const int k_root_actions[9] = {
    ACT_OPEN_PLAYBACK, ACT_OPEN_AUDIO, ACT_OPEN_BLUETOOTH,
    ACT_OPEN_DISPLAY, ACT_OPEN_POWER, ACT_OPEN_THEME,
    ACT_OPEN_TIME, ACT_OPEN_ENCLAVE, ACT_OPEN_ABOUT
};
static const char *const k_root_names[9] = {
    "播放", "音频输出", "蓝牙", "显示", "电源管理", "主题", "日期时间", "飞地", "关于"
};

/* 日期时间入口使用时钟图标：实心圆表盘 + 两根纸色粗指针，随主题反相。 */
static void hs_root_clock_icon(lv_obj_t *hit)
{
    lv_obj_t *dial = lv_obj_create(hit);
    lv_obj_remove_style_all(dial);
    lv_obj_set_pos(dial, (153 - 34) / 2, 27);
    lv_obj_set_size(dial, 34, 34);
    lv_obj_set_style_bg_color(dial, hs_col(s_pal.ink), 0);
    lv_obj_set_style_bg_opa(dial, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(dial, LV_RADIUS_CIRCLE, 0);
    lv_obj_remove_flag(dial, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(dial, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *minute_hand = hs_rect(dial, 15, 5, 3, 12, s_pal.paper);
    lv_obj_t *hour_hand = hs_rect(dial, 16, 15, 12, 3, s_pal.paper);
    lv_obj_set_style_radius(minute_hand, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_radius(hour_hand, LV_RADIUS_CIRCLE, 0);
}

static void hs_build_root(void)
{
    /* 根页顶部只保留居中的“系统设置”和右上返回，不再显示旧版功能计数。 */
    lv_obj_t *title = hs_label(s_parent, 0, 10, HS_W, "系统设置",
                               harmonia_font_cjk(), s_pal.ink, LV_TEXT_ALIGN_CENTER);
    lv_obj_set_style_transform_zoom(title, 416, 0);
    lv_obj_set_style_transform_pivot_x(title, HS_W / 2, 0);
    lv_obj_set_style_transform_pivot_y(title, 0, 0);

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
        case 6: icon = LV_SYMBOL_BELL; break;
        case 7: icon = LV_SYMBOL_UPLOAD; break;
        case 8: icon = LV_SYMBOL_LIST; break;
        default: break;
        }
        /* 图标与标签作为一组在格内垂直居中：图标中心 y=43.5、标签主体 y=83..106。 */
        if (i == 6) {
            hs_root_clock_icon(hit);
        } else {
            lv_obj_t *il = hs_label(hit, 0, 27, cell_w, icon, &lv_font_montserrat_32,
                                    s_pal.ink, LV_TEXT_ALIGN_CENTER);
            lv_obj_set_style_text_line_space(il, 0, 0);
        }
        lv_obj_t *nl = hs_label(hit, 0, 83, cell_w, k_root_names[i], harmonia_font_cjk(),
                                s_pal.ink, LV_TEXT_ALIGN_CENTER);
        /* 格内汉字放大到 150%，以自身中心为缩放轴，保持每列水平居中。 */
        lv_obj_set_style_transform_zoom(nl, 384, 0);
        lv_obj_set_style_transform_pivot_x(nl, cell_w / 2, 0);
        lv_obj_set_style_transform_pivot_y(nl, 0, 0);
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
    case HS_PAGE_TIME: hs_build_time(); break;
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
    s_bt_state_toggle = NULL;
    s_bt_shown_on = -1;
    s_bt_pair_value = NULL;
    s_bt_pair_shown = -1;
    s_bt_delete_idx = -1;
    s_bt_delete_name[0] = '\0';
    s_power_charge_text = NULL;
    s_power_voltage_text = NULL;
    s_time_date_text = NULL;
    s_time_clock_text = NULL;
    s_time_tz_text = NULL;
    s_time_fmt_text = NULL;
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

    /* 请求位已写好。重启前先铺一帧不透明引导画面，避免停在旧设置页或黑屏；
       随后主动重启，app_main 会消费 RTC 请求位并进入安全飞地分支。 */
    lv_obj_t *cover = lv_obj_create(s_parent);
    lv_obj_remove_style_all(cover);
    lv_obj_set_pos(cover, 0, 0);
    lv_obj_set_size(cover, HS_W, HS_H);
    lv_obj_set_style_bg_color(cover, hs_col(s_pal.paper), 0);
    lv_obj_set_style_bg_opa(cover, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(cover, 0, 0);
    lv_obj_add_flag(cover, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(cover, LV_OBJ_FLAG_SCROLLABLE);

    hs_label(cover, 24, 26, 412, "和声 / 系统切换", harmonia_font_cjk(),
             s_pal.ink, LV_TEXT_ALIGN_LEFT);
    hs_rect(cover, 0, 54, HS_W, 2, s_pal.ink);
    hs_label(cover, 24, 94, 412, "03", harmonia_font_num(),
             s_pal.orange, LV_TEXT_ALIGN_LEFT);
    hs_label(cover, 24, 176, 412, "正在进入安全飞地", harmonia_font_cjk(),
             s_pal.ink, LV_TEXT_ALIGN_LEFT);
    hs_label(cover, 24, 210, 412, "正在保存状态并重启播放器", harmonia_font_cjk(),
             s_pal.mid_grey, LV_TEXT_ALIGN_LEFT);
    hs_rect(cover, 24, 292, 64, 8, s_pal.orange);
    hs_rect(cover, 92, 292, 340, 8, s_pal.secondary);
    hs_label(cover, 24, 322, 412, "播放现场已保存 / 正在重启…", harmonia_font_cjk(),
             s_pal.mid_grey, LV_TEXT_ALIGN_LEFT);

    /* 让全屏提示真实上屏后再进入阻塞延时；复位期间 AMOLED 保持这一帧。 */
    lv_refr_now(NULL);
    vTaskDelay(pdMS_TO_TICKS(400));
    esp_restart();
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
        const int delete_idx = s_bt_delete_idx;
        char delete_name[BT_STORE_NAME_MAX];
        memcpy(delete_name, s_bt_delete_name, sizeof(delete_name));
        hs_modal_close();
        if (kind == HS_MODAL_OUTPUT_DIRECT) {
            hs_apply_output_profile(4);
            hs_rebuild();
        } else if (kind == HS_MODAL_UNLOCK_ON) {
            hs_unlock_apply_on();
        } else if (kind == HS_MODAL_ENCLAVE) {
            hs_enter_enclave();
        } else if (kind == HS_MODAL_RESCAN) {
            hs_rescan_confirm();
        } else if (kind == HS_MODAL_BT_DELETE) {
            if (delete_idx >= 0 && delete_idx < bt_store_count()) {
                bt_service_forget(delete_idx);
                char msg[96];
                snprintf(msg, sizeof(msg), "已删除 / %s",
                         delete_name[0] ? delete_name : "蓝牙设备");
                ui_toast_show(msg);
            }
            hs_rebuild();
        }
        return;
    }
    if (action >= ACT_BT_SCAN_DEVICE && action < ACT_BT_SCAN_DEVICE + HS_BT_SCAN_MAX) {
        if (s_modal_kind != HS_MODAL_BT_SCAN || !bt_service_is_enabled()) {
            return;
        }
        int idx = (int)(action - ACT_BT_SCAN_DEVICE);
        bt_scan_result_t result;
        memset(&result, 0, sizeof(result));
        if (!bt_service_scan_get(idx, &result)) {
            return;
        }
        if (bt_store_count() >= BT_STORE_MAX_DEVICES && bt_store_find(result.bda) < 0) {
            ui_toast_show("最多保存 5 个设备，请先删除一个");
            return;
        }
        const char *name = result.name[0] != '\0' ? result.name : "未知设备";
        char msg[96];
        snprintf(msg, sizeof(msg), "正在配对 / %s", name);
        bt_service_scan_connect(idx);
        hs_modal_close();
        hs_rebuild();
        ui_toast_show(msg);
        return;
    }
    if (action >= ACT_THEME_ITEM && action < ACT_THEME_ITEM + HS_THEME_COUNT) {
        uint8_t next = (uint8_t)(action - ACT_THEME_ITEM);
        bool changed = (next != s_theme_idx);
        s_theme_idx = next;
        config_store_set_ui_theme(s_theme_idx);
        hs_modal_close();
        harmonia_theme_reload();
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
        config_store_set_clock_style_v2((uint8_t)idx);
        watchface_set_style((uint8_t)idx);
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
    if (action >= ACT_BT_DELETE && action < ACT_BT_DELETE + BT_STORE_MAX_DEVICES) {
        if (s_modal_kind != HS_MODAL_BT_LIST) {
            return;
        }
        const int idx = (int)(action - ACT_BT_DELETE);
        bt_device_t dev;
        memset(&dev, 0, sizeof(dev));
        if (!bt_store_get(idx, &dev)) {
            hs_modal_close();
            hs_rebuild();
            return;
        }
        hs_confirm_modal(HS_MODAL_BT_DELETE, "删除已配对设备？",
                         "将断开并删除该设备的配对记录。\n已保存的音量与音效设置也会移除。",
                         "删除设备");
        s_bt_delete_idx = idx;
        snprintf(s_bt_delete_name, sizeof(s_bt_delete_name), "%s",
                 dev.name[0] ? dev.name : "蓝牙设备");
        return;
    }
    if (action >= ACT_LIST_ITEM) {
        hs_list_kind_t kind = s_list_kind;
        int idx = (int)(action - ACT_LIST_ITEM);
        hs_modal_close();
        hs_list_apply(kind, idx);
        /* 普通选项当场生效并重建；直通/主题/飞地等会另开确认或等待重启。 */
        if (s_modal == NULL) hs_rebuild();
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
    case ACT_OPEN_TIME: hs_page_enter(HS_PAGE_TIME); return;
    case ACT_OPEN_ENCLAVE: hs_page_enter(HS_PAGE_ENCLAVE); return;
    case ACT_OPEN_ABOUT: hs_page_enter(HS_PAGE_ABOUT); return;

    case ACT_TIME_DATE: time_date_popup_show_date(); return;
    case ACT_TIME_TIME: time_date_popup_show_time(); return;
    case ACT_TIME_TZ: time_date_popup_show_tz(); return;
    case ACT_TIME_FORMAT: hs_show_option_list(HS_LIST_TIME_FORMAT, "时间格式"); return;

    case ACT_PLAY_LOOP: hs_show_option_list(HS_LIST_LOOP, "循环模式"); return;
    case ACT_PLAY_MODE: hs_show_option_list(HS_LIST_PLAY_MODE, "播放模式"); return;
    case ACT_PLAY_SLEEP: hs_show_option_list(HS_LIST_SLEEP, "睡眠定时"); return;
    case ACT_PLAY_RESCAN:
        hs_confirm_modal(HS_MODAL_RESCAN, "扫描曲库？",
                         "将停止播放并删除已存的播放列表缓存，\n重启后自动重新扫描曲库。是否继续？",
                         "重新扫描");
        return;

    case ACT_AUDIO_OUTPUT: hs_show_option_list(HS_LIST_OUTPUT, "输出模式"); return;
    case ACT_AUDIO_GAIN:
        if (config_store_get_output_profile() > 2u) {
            /* 非耳机输出时增益不可调：不打开列表，只在屏幕下方居中提示。 */
            ui_toast_show("需要输出为耳机");
            return;
        }
        hs_show_option_list(HS_LIST_HP_GAIN, "耳机增益");
        return;
    case ACT_AUDIO_SOUND: hs_show_option_list(HS_LIST_SOUND, "音效模式"); return;
    case ACT_AUDIO_FILTER: hs_show_option_list(HS_LIST_FILTER, "过采样滤波"); return;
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
    case ACT_BT_CODEC: {
        uint8_t cur = bt_service_get_codec_pref();
        uint8_t next = (cur >= BT_CODEC_PREF_MAX) ? BT_CODEC_PREF_AUTO
                                                   : (uint8_t)(cur + 1);
        bt_service_set_codec_pref(next);
        char msg[64];
        snprintf(msg, sizeof(msg), "蓝牙编码：%s%s", hs_codec_pref_name(next),
                 bt_service_is_enabled() ? "（正在重连）" : "");
        ui_toast_show(msg);
        hs_label_set_text(s_bt_codec_value, hs_codec_pref_name(next));
        return;
    }
    case ACT_BT_LIST: hs_show_bt_list(); return;
    case ACT_BT_SEARCH: hs_show_bt_scan(); return;
    case ACT_BT_RESCAN:
        if (s_modal_kind != HS_MODAL_BT_SCAN) return;
        if (!bt_service_is_enabled()) {
            hs_modal_close();
            hs_rebuild();
            ui_toast_show("请先开启蓝牙");
            return;
        }
        if (s_bt_scan_list != NULL) {
            lv_obj_scroll_to_y(s_bt_scan_list, 0, LV_ANIM_OFF);
        }
        hs_bt_scan_restart();
        return;

    case ACT_DISPLAY_OFF: hs_show_option_list(HS_LIST_SCREEN_OFF, "屏幕超时"); return;
    case ACT_DISPLAY_LYRIC_OFF: hs_show_option_list(HS_LIST_LYRICS_OFF, "歌词显示超时"); return;
    case ACT_DISPLAY_ROTATE: hs_show_option_list(HS_LIST_ROTATE, "旋转方向"); return;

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
    s_bt_state_toggle = NULL;
    s_bt_shown_on = -1;
    s_bt_pair_value = NULL;
    s_bt_pair_shown = -1;
    s_bt_codec_value = NULL;
    s_bt_note = NULL;
    s_bt_note_last[0] = '\0';
    s_power_charge_text = NULL;
    s_power_voltage_text = NULL;
    s_theme_idx = config_store_get_ui_theme();
    if (s_theme_idx >= HS_THEME_COUNT) {
        s_theme_idx = 0;
    }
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
        int shown = s_bt_shown_on;
        hs_refresh_bt_state(false);
        /* 开启后3分钟未连接会自动关闭，或用户/系统在别处改变开关意图：
           页面必须同步隐藏「搜索设备」并退出正在轮询的扫描弹窗。 */
        if (shown >= 0 && shown != (int)bt_service_is_enabled()) {
            hs_rebuild();
            return;
        }
        int paired = bt_store_count();
        if (s_bt_pair_value != NULL && paired != s_bt_pair_shown) {
            char val[48];
            snprintf(val, sizeof(val), "%d 台设备  >", paired);
            lv_label_set_text(s_bt_pair_value, val);
            s_bt_pair_shown = paired;
        }
        hs_bt_note_update();
        if (s_modal_kind == HS_MODAL_BT_SCAN) {
            hs_bt_scan_update(false);
        }
    } else if (s_page == HS_PAGE_POWER) {
        hs_refresh_power_values(false);
    } else if (s_page == HS_PAGE_TIME) {
        hs_refresh_time_values(false);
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
    s_bt_state_toggle = NULL;
    s_bt_pair_value = NULL;
    s_bt_pair_shown = -1;
    s_bt_codec_value = NULL;
    s_bt_note = NULL;
    s_bt_note_last[0] = '\0';
    s_power_charge_text = NULL;
    s_power_voltage_text = NULL;
    s_time_date_text = NULL;
    s_time_clock_text = NULL;
    s_time_tz_text = NULL;
    s_time_fmt_text = NULL;
}
