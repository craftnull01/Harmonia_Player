#include "ui/harmonia_recorder_ui.h"

#include <stdio.h>
#include <string.h>

#include "core/hardware/audio/harmonia_recorder.h"
#include "core/utils/power_service.h"
#include "ui/harmonia_fonts/harmonia_fonts.h"
#include "ui/harmonia_settings.h"
#include "ui/toast.h"

#include "esp_log.h"
#include "lvgl.h"

LV_FONT_DECLARE(font_standby_time);

/*
 * 飞地录音机界面。
 *
 * 版式取自效果图，但尺寸统一为 460×460，并只使用 Harmonia 当前主题的
 * paper / line / ink / orange / muted 五种颜色，夜墨主题下也能正常阅读。
 * 界面不做任何阻塞式音频读写，后台任务进度由 50 ms LVGL 定时器读取。
 */

static const char *TAG = "recorder_ui";

#define REC_UI_W            460
#define REC_UI_H            460
#define REC_UI_BAR_COUNT    26
#define REC_UI_TEXT_LEN     96

static bool s_built;
static bool s_visible;
static bool s_close_pending;
static bool s_stop_pending;
static bool s_seeking;
static bool s_list_visible;
static bool s_hold_awake;
static char s_last_text_timer[16];

static lv_obj_t *s_root;
static lv_obj_t *s_badge;
static lv_obj_t *s_lbl_badge;
static lv_obj_t *s_lbl_timer;
static lv_obj_t *s_lbl_info;
static lv_timer_t *s_timer;

static lv_obj_t *s_bars[REC_UI_BAR_COUNT];
static uint8_t s_bar_heights[REC_UI_BAR_COUNT];
static bool s_bars_active;

static lv_obj_t *s_seek_slider;

static lv_obj_t *s_btn_left;
static lv_obj_t *s_lbl_left_icon;
static lv_obj_t *s_lbl_left_text;
static lv_obj_t *s_btn_center;
static lv_obj_t *s_lbl_center_icon;
static lv_obj_t *s_lbl_center_text;
static lv_obj_t *s_btn_right;

static lv_obj_t *s_list_panel;
static lv_obj_t *s_list_cont;
static lv_obj_t *s_lbl_list_count;

static harmonia_recorder_item_t s_items[HARMONIA_RECORDER_MAX_FILES];
static int s_item_count;
static char s_selected_name[48];
static uint32_t s_selected_duration_ms;
static bool s_has_selection;

static void rec_refresh_list(void);

static inline lv_color_t rec_col(uint8_t role)
{
    return lv_color_hex(harmonia_theme_color(role));
}

/* ------------------------------------------------------------------ */
/* 基础控件：和 inner_world_ui 的飞地视觉保持同一套线段/字体语言          */
/* ------------------------------------------------------------------ */

static lv_obj_t *rec_rect(lv_obj_t *parent, int x, int y, int w, int h,
                          uint8_t role, lv_opa_t opa)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, rec_col(role), 0);
    lv_obj_set_style_bg_opa(o, opa, 0);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *rec_label(lv_obj_t *parent, int x, int y, int w,
                           const char *text, const lv_font_t *font,
                           uint8_t role, lv_text_align_t align)
{
    lv_obj_t *o = lv_label_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_width(o, w);
    lv_obj_set_height(o, LV_SIZE_CONTENT);
    lv_obj_set_style_text_font(o, font, 0);
    lv_obj_set_style_text_color(o, rec_col(role), 0);
    lv_obj_set_style_text_align(o, align, 0);
    lv_obj_set_style_text_line_space(o, 1, 0);
    lv_label_set_long_mode(o, LV_LABEL_LONG_WRAP);
    lv_label_set_text(o, text != NULL ? text : "");
    return o;
}

/* 与 USB 存储页相同：16px 中文放大到约 26px，作为标题。 */
static void rec_scale_title(lv_obj_t *label)
{
    lv_obj_set_style_transform_zoom(label, 416, 0);
    lv_obj_set_style_transform_pivot_x(label, 0, 0);
    lv_obj_set_style_transform_pivot_y(label, 0, 0);
}

/* 16px 字体放大到约 19px，用于行内正文/按钮文案。 */
static void rec_scale_body(lv_obj_t *label)
{
    lv_obj_set_style_transform_zoom(label, 300, 0);
    lv_obj_set_style_transform_pivot_x(label, 0, 0);
    lv_obj_set_style_transform_pivot_y(label, 0, 0);
}

static lv_obj_t *rec_border_box(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *o = rec_rect(parent, x, y, w, h, 0, LV_OPA_COVER);
    lv_obj_set_style_border_color(o, rec_col(2), 0);
    lv_obj_set_style_border_width(o, 1, 0);
    lv_obj_set_style_border_opa(o, LV_OPA_COVER, 0);
    return o;
}

static lv_obj_t *rec_make_button(lv_obj_t *parent, int x, int y, int w, int h,
                                 const char *icon, const char *text,
                                 lv_event_cb_t cb,
                                 lv_obj_t **icon_out, lv_obj_t **text_out)
{
    lv_obj_t *btn = rec_rect(parent, x, y, w, h, 0, LV_OPA_COVER);
    lv_obj_set_style_border_color(btn, rec_col(2), 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(btn, rec_col(1), LV_STATE_PRESSED);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *ic = lv_label_create(btn);
    lv_obj_remove_style_all(ic);
    lv_obj_set_style_text_font(ic, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(ic, rec_col(2), 0);
    lv_obj_set_width(ic, w);
    lv_obj_set_style_text_align(ic, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(ic, 0, 10);
    lv_label_set_text(ic, icon);

    lv_obj_t *lb = lv_label_create(btn);
    lv_obj_remove_style_all(lb);
    lv_obj_set_style_text_font(lb, harmonia_font_cjk(), 0);
    lv_obj_set_style_text_color(lb, rec_col(2), 0);
    lv_obj_set_width(lb, w);
    lv_obj_set_style_text_align(lb, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(lb, 0, 43);
    lv_obj_set_style_transform_zoom(lb, 295, 0);
    lv_obj_set_style_transform_pivot_x(lb, w / 2, 0);
    lv_obj_set_style_transform_pivot_y(lb, 0, 0);
    lv_label_set_text(lb, text);

    if (icon_out != NULL) {
        *icon_out = ic;
    }
    if (text_out != NULL) {
        *text_out = lb;
    }
    return btn;
}

static void rec_set_text(lv_obj_t *label, const char *text)
{
    if (label == NULL) {
        return;
    }
    const char *cur = lv_label_get_text(label);
    if (cur != NULL && strcmp(cur, text) == 0) {
        return;
    }
    lv_label_set_text(label, text);
}

/* ------------------------------------------------------------------ */
/* 时间/文件名格式化                                                    */
/* ------------------------------------------------------------------ */

static void rec_format_clock(uint32_t ms, char *out, size_t size)
{
    const uint32_t total = ms / 1000u;
    const uint32_t h = total / 3600u;
    const uint32_t m = (total % 3600u) / 60u;
    const uint32_t s = total % 60u;
    snprintf(out, size, "%02lu:%02lu:%02lu",
             (unsigned long)h, (unsigned long)m, (unsigned long)s);
}

static void rec_full_path(const char *name, char *out, size_t size)
{
    snprintf(out, size, "%s/%s", HARMONIA_RECORDER_DIR, name);
}

static void rec_select_from_name(const char *name)
{
    if (name == NULL || name[0] == '\0') {
        return;
    }
    snprintf(s_selected_name, sizeof(s_selected_name), "%s", name);
    s_has_selection = true;
    s_selected_duration_ms = 0;
    for (int i = 0; i < s_item_count; i++) {
        if (strcmp(s_items[i].name, s_selected_name) == 0) {
            s_selected_duration_ms = s_items[i].duration_ms;
            break;
        }
    }
}

/* 刷新文件列表并尽量保留当前选择；目录为空或旧选择被删除时落到最新一条。 */
static void rec_refresh_items(void)
{
    s_item_count = harmonia_recorder_scan(s_items, HARMONIA_RECORDER_MAX_FILES);
    if (s_item_count <= 0) {
        s_item_count = 0;
        s_has_selection = false;
        s_selected_name[0] = '\0';
        s_selected_duration_ms = 0;
        return;
    }

    if (s_has_selection) {
        for (int i = 0; i < s_item_count; i++) {
            if (strcmp(s_items[i].name, s_selected_name) == 0) {
                s_selected_duration_ms = s_items[i].duration_ms;
                return;
            }
        }
    }
    rec_select_from_name(s_items[0].name);
}

/* ------------------------------------------------------------------ */
/* 录音列表弹层                                                         */
/* ------------------------------------------------------------------ */

static void rec_list_row_play_cb(lv_event_t *e)
{
    const int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= s_item_count) {
        return;
    }

    harmonia_recorder_status_t st;
    harmonia_recorder_get_status(&st);
    if (st.mode != HARMONIA_REC_MODE_IDLE) {
        ui_toast_show("请先停止录音或回放");
        return;
    }

    char path[HARMONIA_RECORDER_MAX_FILES + 256];
    rec_full_path(s_items[idx].name, path, sizeof(path));
    rec_select_from_name(s_items[idx].name);
    if (!harmonia_recorder_start_playback(path)) {
        ui_toast_show(harmonia_recorder_last_error());
        return;
    }
    s_stop_pending = false;
    s_list_visible = false;
    lv_obj_add_flag(s_list_panel, LV_OBJ_FLAG_HIDDEN);
    ESP_LOGI(TAG, "从列表回放：%s", s_items[idx].name);
}

static void rec_list_row_delete_cb(lv_event_t *e)
{
    const int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= s_item_count) {
        return;
    }

    harmonia_recorder_status_t st;
    harmonia_recorder_get_status(&st);
    if (st.mode != HARMONIA_REC_MODE_IDLE) {
        ui_toast_show("请先停止录音或回放");
        return;
    }

    char path[HARMONIA_RECORDER_MAX_FILES + 256];
    rec_full_path(s_items[idx].name, path, sizeof(path));
    if (strcmp(s_selected_name, s_items[idx].name) == 0) {
        s_has_selection = false;
        s_selected_name[0] = '\0';
    }
    if (harmonia_recorder_delete_file(path)) {
        ui_toast_show("录音已删除");
    } else {
        ui_toast_show("录音删除失败");
    }

    rec_refresh_items();
    rec_refresh_list();
}

static void rec_refresh_list(void)
{
    if (s_list_cont == NULL) {
        return;
    }
    lv_obj_clean(s_list_cont);

    char count[32];
    snprintf(count, sizeof(count), "%d 条", s_item_count);
    rec_set_text(s_lbl_list_count, count);

    if (s_item_count == 0) {
        lv_obj_t *empty = lv_label_create(s_list_cont);
        lv_obj_remove_style_all(empty);
        lv_obj_set_size(empty, 382, 100);
        lv_obj_set_style_text_font(empty, harmonia_font_cjk(), 0);
        lv_obj_set_style_text_color(empty, rec_col(5), 0);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(empty, "暂无录音");
        return;
    }

    for (int i = 0; i < s_item_count; i++) {
        lv_obj_t *row = lv_obj_create(s_list_cont);
        lv_obj_remove_style_all(row);
        lv_obj_set_size(row, 382, 54);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *play = lv_obj_create(row);
        lv_obj_remove_style_all(play);
        lv_obj_set_pos(play, 0, 0);
        lv_obj_set_size(play, 302, 52);
        lv_obj_set_style_bg_opa(play, LV_OPA_TRANSP, 0);
        lv_obj_add_flag(play, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(play, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_color(play, rec_col(1), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(play, LV_OPA_40, LV_STATE_PRESSED);
        lv_obj_add_event_cb(play, rec_list_row_play_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);

        lv_obj_t *name = lv_label_create(play);
        lv_obj_remove_style_all(name);
        lv_obj_set_pos(name, 4, 3);
        lv_obj_set_size(name, 294, 20);
        lv_obj_set_style_text_font(name, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(name, rec_col(2), 0);
        lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
        lv_label_set_text(name, s_items[i].name);

        char meta[64];
        char dur[16];
        rec_format_clock(s_items[i].duration_ms, dur, sizeof(dur));
        snprintf(meta, sizeof(meta), "%s    %lu KB", dur,
                 (unsigned long)((s_items[i].file_bytes + 1023u) / 1024u));
        lv_obj_t *info = lv_label_create(play);
        lv_obj_remove_style_all(info);
        lv_obj_set_pos(info, 4, 26);
        lv_obj_set_style_text_font(info, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(info, rec_col(5), 0);
        lv_label_set_text(info, meta);

        lv_obj_t *del = lv_obj_create(row);
        lv_obj_remove_style_all(del);
        lv_obj_set_pos(del, 314, 11);
        lv_obj_set_size(del, 66, 32);
        lv_obj_set_style_bg_color(del, rec_col(0), 0);
        lv_obj_set_style_bg_opa(del, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(del, rec_col(2), 0);
        lv_obj_set_style_border_width(del, 1, 0);
        lv_obj_add_flag(del, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(del, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(del, rec_list_row_delete_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);

        lv_obj_t *dl = lv_label_create(del);
        lv_obj_remove_style_all(dl);
        lv_obj_set_style_text_font(dl, harmonia_font_cjk(), 0);
        lv_obj_set_style_text_color(dl, rec_col(2), 0);
        lv_label_set_text(dl, "删除");
        lv_obj_center(dl);

        rec_rect(row, 0, 53, 382, 1, 1, LV_OPA_COVER);
    }
}

/* ------------------------------------------------------------------ */
/* 主界面按钮                                                           */
/* ------------------------------------------------------------------ */

static void rec_set_center_style(bool accent, bool enabled)
{
    const uint8_t bg = accent ? 3u : 2u;
    lv_obj_set_style_bg_color(s_btn_center, rec_col(bg), 0);
    lv_obj_set_style_bg_opa(s_btn_center, enabled ? LV_OPA_COVER : LV_OPA_40, 0);
    lv_obj_set_style_text_color(s_lbl_center_icon, rec_col(0), 0);
    lv_obj_set_style_text_color(s_lbl_center_text, rec_col(0), 0);
    lv_obj_set_style_border_width(s_btn_center, accent ? 0 : 1, 0);
}

static void rec_set_left_enabled(bool enabled)
{
    lv_obj_set_style_opa(s_btn_left, enabled ? LV_OPA_COVER : LV_OPA_40, 0);
    lv_obj_set_style_bg_opa(s_btn_left, enabled ? LV_OPA_COVER : LV_OPA_30, 0);
}

static void rec_reset_seek_slider(void)
{
    if (s_seek_slider != NULL) {
        lv_slider_set_value(s_seek_slider, 0, LV_ANIM_OFF);
    }
}

static void rec_update_buttons(const harmonia_recorder_status_t *st)
{
    switch (st->mode) {
    case HARMONIA_REC_MODE_RECORDING:
        rec_set_left_enabled(true);
        rec_set_text(s_lbl_left_icon, LV_SYMBOL_PAUSE);
        rec_set_text(s_lbl_left_text, "暂停");
        rec_set_center_style(true, !s_stop_pending);
        rec_set_text(s_lbl_center_icon, LV_SYMBOL_STOP);
        rec_set_text(s_lbl_center_text, s_stop_pending ? "保存中…" : "停止保存");
        break;
    case HARMONIA_REC_MODE_REC_PAUSED:
        rec_set_left_enabled(true);
        rec_set_text(s_lbl_left_icon, LV_SYMBOL_PLAY);
        rec_set_text(s_lbl_left_text, "继续");
        rec_set_center_style(true, !s_stop_pending);
        rec_set_text(s_lbl_center_icon, LV_SYMBOL_STOP);
        rec_set_text(s_lbl_center_text, s_stop_pending ? "保存中…" : "停止保存");
        break;
    case HARMONIA_REC_MODE_PLAYING:
        rec_set_left_enabled(true);
        rec_set_text(s_lbl_left_icon, LV_SYMBOL_PAUSE);
        rec_set_text(s_lbl_left_text, "暂停");
        rec_set_center_style(false, true);
        rec_set_text(s_lbl_center_icon, LV_SYMBOL_STOP);
        rec_set_text(s_lbl_center_text, "停止回放");
        break;
    case HARMONIA_REC_MODE_PLAY_PAUSED:
        rec_set_left_enabled(true);
        rec_set_text(s_lbl_left_icon, LV_SYMBOL_PLAY);
        rec_set_text(s_lbl_left_text, "继续");
        rec_set_center_style(false, true);
        rec_set_text(s_lbl_center_icon, LV_SYMBOL_STOP);
        rec_set_text(s_lbl_center_text, "停止回放");
        break;
    case HARMONIA_REC_MODE_IDLE:
    default:
        rec_set_left_enabled(s_has_selection);
        rec_set_text(s_lbl_left_icon, LV_SYMBOL_PLAY);
        rec_set_text(s_lbl_left_text, s_has_selection ? "回放最新" : "暂无录音");
        rec_set_center_style(true, true);
        rec_set_text(s_lbl_center_icon, "REC");
        rec_set_text(s_lbl_center_text, "开始录音");
        break;
    }
}

static void rec_update_badge(const harmonia_recorder_status_t *st)
{
    const char *text = NULL;
    uint8_t color_role = 2;
    switch (st->mode) {
    case HARMONIA_REC_MODE_RECORDING:
        text = LV_SYMBOL_BULLET " REC";
        color_role = 3;
        break;
    case HARMONIA_REC_MODE_REC_PAUSED:
        text = "PAUSE";
        break;
    case HARMONIA_REC_MODE_PLAYING:
        text = LV_SYMBOL_PLAY " PLAY";
        break;
    case HARMONIA_REC_MODE_PLAY_PAUSED:
        text = "HOLD";
        break;
    default:
        break;
    }
    if (text == NULL) {
        lv_obj_add_flag(s_badge, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_clear_flag(s_badge, LV_OBJ_FLAG_HIDDEN);
    rec_set_text(s_lbl_badge, text);
    lv_obj_set_style_text_color(s_lbl_badge, rec_col(color_role), 0);
    lv_obj_set_style_border_color(s_badge, rec_col(color_role), 0);
}

/* 26 段电平柱：真实采集/回放峰值驱动，带快起慢落的包络。 */
static void rec_update_bars(uint8_t peak, bool active)
{
    static const uint8_t weights[REC_UI_BAR_COUNT] = {
        24, 31, 38, 46, 55, 63, 78, 61, 72, 88, 79, 96, 100,
        82, 68, 88, 98, 79, 72, 89, 74, 62, 55, 43, 32, 22,
    };
    int level = peak;
    if (level > 0) {
        level += level / 2;
        if (level > 255) {
            level = 255;
        }
    }
    if (active != s_bars_active) {
        s_bars_active = active;
        for (int i = 0; i < REC_UI_BAR_COUNT; i++) {
            lv_obj_set_style_bg_color(s_bars[i], rec_col(active ? 3u : 4u), 0);
            lv_obj_set_style_bg_opa(s_bars[i], active ? LV_OPA_COVER : LV_OPA_40, 0);
        }
    }

    for (int i = 0; i < REC_UI_BAR_COUNT; i++) {
        int target = 4;
        if (active && level > 0) {
            target = 4 + (level * (int)weights[i] * 50) / (255 * 100);
        }
        int h = s_bar_heights[i];
        if (h < 4) {
            h = 4;
        }
        if (target > h) {
            h += (target - h + 1) / 2;
        } else if (target < h) {
            h -= (h - target + 3) / 4;
        }
        if (h < 4) {
            h = 4;
        }
        if (h > 58) {
            h = 58;
        }
        if (h != s_bar_heights[i]) {
            s_bar_heights[i] = (uint8_t)h;
            lv_obj_set_y(s_bars[i], 84 - h);
            lv_obj_set_height(s_bars[i], h);
        }
    }
}

/* ------------------------------------------------------------------ */
/* 状态刷新 + 保存完成事件                                               */
/* ------------------------------------------------------------------ */

static void rec_ui_tick_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_visible) {
        return;
    }

    harmonia_recorder_save_event_t event;
    if (harmonia_recorder_take_save_event(&event)) {
        s_stop_pending = false;
        if (event.success) {
            rec_select_from_name(event.name);
            rec_refresh_items();
            ui_toast_show("录音已保存");
            ESP_LOGI(TAG, "保存完成：%s", event.name);
        } else {
            ui_toast_show("录音保存失败");
            ESP_LOGW(TAG, "保存失败：%s (%s)", event.name, harmonia_recorder_last_error());
        }
        if (s_close_pending) {
            s_close_pending = false;
            s_visible = false;
            lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
            if (s_hold_awake) {
                power_service_set_hold_awake(false);
                s_hold_awake = false;
            }
            return;
        }
    }

    harmonia_recorder_status_t st;
    harmonia_recorder_get_status(&st);
    const bool busy = st.mode != HARMONIA_REC_MODE_IDLE;
    if (busy != s_hold_awake) {
        power_service_set_hold_awake(busy);
        s_hold_awake = busy;
    }

    if (s_close_pending && st.mode == HARMONIA_REC_MODE_IDLE && !s_stop_pending) {
        s_close_pending = false;
        s_visible = false;
        lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
        if (s_hold_awake) {
            power_service_set_hold_awake(false);
            s_hold_awake = false;
        }
        return;
    }
    if (st.mode == HARMONIA_REC_MODE_IDLE) {
        s_stop_pending = false;
    }

    char timer_text[16];
    const uint32_t shown_ms = (st.mode == HARMONIA_REC_MODE_IDLE) ? 0u : st.position_ms;
    rec_format_clock(shown_ms, timer_text, sizeof(timer_text));
    if (strcmp(timer_text, s_last_text_timer) != 0) {
        snprintf(s_last_text_timer, sizeof(s_last_text_timer), "%s", timer_text);
        lv_label_set_text(s_lbl_timer, timer_text);
    }

    char info[REC_UI_TEXT_LEN];
    if (st.mode == HARMONIA_REC_MODE_RECORDING ||
        st.mode == HARMONIA_REC_MODE_REC_PAUSED) {
        char tbuf[16];
        rec_format_clock(st.position_ms, tbuf, sizeof(tbuf));
        snprintf(info, sizeof(info), "%s / %s", st.name, tbuf);
    } else if (st.mode == HARMONIA_REC_MODE_PLAYING ||
               st.mode == HARMONIA_REC_MODE_PLAY_PAUSED) {
        char tbuf[16];
        rec_format_clock(st.total_ms, tbuf, sizeof(tbuf));
        snprintf(info, sizeof(info), "%s / %s", st.name, tbuf);
    } else if (s_has_selection) {
        char tbuf[16];
        rec_format_clock(s_selected_duration_ms, tbuf, sizeof(tbuf));
        snprintf(info, sizeof(info), "%s / %s", s_selected_name, tbuf);
    } else {
        snprintf(info, sizeof(info), "READY / 480 KB/MIN");
    }
    rec_set_text(s_lbl_info, info);

    rec_update_buttons(&st);
    rec_update_badge(&st);
    rec_update_bars(st.peak, busy);

    if (st.mode == HARMONIA_REC_MODE_PLAYING ||
        st.mode == HARMONIA_REC_MODE_PLAY_PAUSED) {
        if (!s_seeking && st.total_ms > 0) {
            int32_t value = (int32_t)(((uint64_t)st.position_ms * 1000u) / st.total_ms);
            if (value < 0) {
                value = 0;
            }
            if (value > 1000) {
                value = 1000;
            }
            lv_slider_set_value(s_seek_slider, value, LV_ANIM_OFF);
        }
    } else if (st.mode == HARMONIA_REC_MODE_IDLE) {
        rec_reset_seek_slider();
    }
}

/* ------------------------------------------------------------------ */
/* 交互回调                                                             */
/* ------------------------------------------------------------------ */

static void rec_close_now(void)
{
    if (!s_built) {
        return;
    }
    s_close_pending = false;
    s_stop_pending = false;
    s_seeking = false;
    s_visible = false;
    s_list_visible = false;
    lv_obj_add_flag(s_list_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
    if (s_hold_awake) {
        power_service_set_hold_awake(false);
        s_hold_awake = false;
    }
}

static void rec_back_cb(lv_event_t *e)
{
    (void)e;
    harmonia_recorder_status_t st;
    harmonia_recorder_get_status(&st);
    switch (st.mode) {
    case HARMONIA_REC_MODE_RECORDING:
    case HARMONIA_REC_MODE_REC_PAUSED:
        if (!s_stop_pending) {
            s_stop_pending = true;
            harmonia_recorder_stop_recording();
        }
        s_close_pending = true;
        break;
    case HARMONIA_REC_MODE_PLAYING:
    case HARMONIA_REC_MODE_PLAY_PAUSED:
        harmonia_recorder_stop_playback();
        s_close_pending = true;
        break;
    default:
        rec_close_now();
        break;
    }
}

static void rec_left_cb(lv_event_t *e)
{
    (void)e;
    harmonia_recorder_status_t st;
    harmonia_recorder_get_status(&st);
    switch (st.mode) {
    case HARMONIA_REC_MODE_RECORDING:
    case HARMONIA_REC_MODE_REC_PAUSED:
        if (!s_stop_pending) {
            harmonia_recorder_toggle_recording_pause();
        }
        break;
    case HARMONIA_REC_MODE_PLAYING:
    case HARMONIA_REC_MODE_PLAY_PAUSED:
        harmonia_recorder_toggle_playback_pause();
        break;
    default:
        if (!s_has_selection) {
            ui_toast_show("暂无录音");
            return;
        }
        {
            char path[256];
            rec_full_path(s_selected_name, path, sizeof(path));
            if (!harmonia_recorder_start_playback(path)) {
                ui_toast_show(harmonia_recorder_last_error());
                ESP_LOGW(TAG, "回放启动失败：%s", harmonia_recorder_last_error());
                return;
            }
            s_stop_pending = false;
            s_list_visible = false;
            lv_obj_add_flag(s_list_panel, LV_OBJ_FLAG_HIDDEN);
            ESP_LOGI(TAG, "回放：%s", s_selected_name);
        }
        break;
    }
}

static void rec_center_cb(lv_event_t *e)
{
    (void)e;
    harmonia_recorder_status_t st;
    harmonia_recorder_get_status(&st);
    switch (st.mode) {
    case HARMONIA_REC_MODE_IDLE:
        if (harmonia_recorder_start_recording()) {
            s_stop_pending = false;
            s_close_pending = false;
            s_list_visible = false;
            lv_obj_add_flag(s_list_panel, LV_OBJ_FLAG_HIDDEN);
            ESP_LOGI(TAG, "开始录音");
        } else {
            ui_toast_show(harmonia_recorder_last_error());
            ESP_LOGW(TAG, "录音启动失败：%s", harmonia_recorder_last_error());
        }
        break;
    case HARMONIA_REC_MODE_RECORDING:
    case HARMONIA_REC_MODE_REC_PAUSED:
        if (!s_stop_pending) {
            s_stop_pending = true;
            harmonia_recorder_stop_recording();
            rec_update_buttons(&st);
        }
        break;
    case HARMONIA_REC_MODE_PLAYING:
    case HARMONIA_REC_MODE_PLAY_PAUSED:
        harmonia_recorder_stop_playback();
        break;
    default:
        break;
    }
}

static void rec_seek_cb(lv_event_t *e)
{
    const lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        s_seeking = true;
        return;
    }
    if (code == LV_EVENT_RELEASED) {
        harmonia_recorder_status_t st;
        harmonia_recorder_get_status(&st);
        if (st.mode == HARMONIA_REC_MODE_PLAYING ||
            st.mode == HARMONIA_REC_MODE_PLAY_PAUSED) {
            if (st.total_ms > 0) {
                const int32_t v = lv_slider_get_value(s_seek_slider);
                const uint32_t target = (uint32_t)(((uint64_t)st.total_ms * (uint32_t)v) / 1000u);
                harmonia_recorder_seek_ms(target);
            }
        } else {
            rec_reset_seek_slider();
        }
        s_seeking = false;
    }
}

static void rec_open_list_cb(lv_event_t *e)
{
    (void)e;
    rec_refresh_items();
    rec_refresh_list();
    s_list_visible = true;
    lv_obj_clear_flag(s_list_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_list_panel);
    lv_obj_scroll_to_y(s_list_cont, 0, LV_ANIM_OFF);
}

static void rec_close_list_cb(lv_event_t *e)
{
    (void)e;
    s_list_visible = false;
    lv_obj_add_flag(s_list_panel, LV_OBJ_FLAG_HIDDEN);
}

/* ------------------------------------------------------------------ */
/* 创建                                                                 */
/* ------------------------------------------------------------------ */

static void rec_build_status_panel(void)
{
    lv_obj_t *panel = rec_border_box(s_root, 20, 88, 420, 130);

    /* 顶栏信息条：格式 + 码率/SD。两格用竖线分隔，文本全部为 ASCII。 */
    rec_rect(panel, 0, 29, 420, 1, 2, LV_OPA_COVER);
    rec_rect(panel, 217, 0, 1, 29, 2, LV_OPA_COVER);
    lv_obj_t *l = rec_label(panel, 8, 7, 202, "IMA-ADPCM / 16kHz / MONO",
                            &lv_font_montserrat_14, 2, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_text_letter_space(l, 0, 0);
    l = rec_label(panel, 226, 7, 185, "480 KB/MIN / SD OK",
                  &lv_font_montserrat_14, 2, LV_TEXT_ALIGN_RIGHT);
    lv_obj_set_style_text_letter_space(l, 0, 0);

    s_badge = rec_border_box(panel, 338, 39, 70, 24);
    lv_obj_set_style_border_width(s_badge, 1, 0);
    s_lbl_badge = rec_label(s_badge, 0, 3, 70, "PLAY",
                            &lv_font_montserrat_14, 2, LV_TEXT_ALIGN_CENTER);
    lv_label_set_long_mode(s_lbl_badge, LV_LABEL_LONG_CLIP);
    lv_obj_add_flag(s_badge, LV_OBJ_FLAG_HIDDEN);

    /* 与黑胶表盘同源的大号粗体数字，直立且比原先的 48px 斜体数字更贴近效果图。 */
    s_lbl_timer = rec_label(panel, 20, 33, 320, "00:00:00",
                            &font_standby_time, 2, LV_TEXT_ALIGN_CENTER);
    lv_obj_set_height(s_lbl_timer, 52);
    lv_label_set_long_mode(s_lbl_timer, LV_LABEL_LONG_CLIP);

    s_lbl_info = rec_label(panel, 12, 99, 396, "READY / 480 KB/MIN",
                           &lv_font_montserrat_14, 2, LV_TEXT_ALIGN_CENTER);
    lv_label_set_long_mode(s_lbl_info, LV_LABEL_LONG_DOT);
    lv_obj_set_height(s_lbl_info, 20);
}

static void rec_build_meter_panel(void)
{
    lv_obj_t *panel = rec_border_box(s_root, 20, 230, 420, 122);

    /* 三条参考线，和效果图的电平图区一致。 */
    for (int i = 0; i < 3; i++) {
        rec_rect(panel, 22, 17 + i * 19, 376, 1, 1, LV_OPA_70);
    }
    for (int i = 0; i < REC_UI_BAR_COUNT; i++) {
        lv_obj_t *bar = rec_rect(panel, 22 + i * 14, 80, 8, 4, 4, LV_OPA_40);
        s_bars[i] = bar;
        s_bar_heights[i] = 4;
    }
    s_bars_active = false;
    rec_rect(panel, 14, 85, 392, 1, 2, LV_OPA_COVER);

    s_seek_slider = lv_slider_create(panel);
    lv_obj_remove_style_all(s_seek_slider);
    lv_obj_set_pos(s_seek_slider, 18, 97);
    lv_obj_set_size(s_seek_slider, 384, 8);
    lv_slider_set_range(s_seek_slider, 0, 1000);
    lv_slider_set_value(s_seek_slider, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_seek_slider, rec_col(1), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_seek_slider, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s_seek_slider, 0, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_seek_slider, rec_col(3), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_seek_slider, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_seek_slider, 0, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_seek_slider, rec_col(2), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(s_seek_slider, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_radius(s_seek_slider, 0, LV_PART_KNOB);
    lv_obj_set_style_width(s_seek_slider, 10, LV_PART_KNOB);
    lv_obj_set_style_height(s_seek_slider, 16, LV_PART_KNOB);
    lv_obj_set_style_pad_all(s_seek_slider, 0, 0);
    lv_obj_add_flag(s_seek_slider, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_seek_slider, rec_seek_cb, LV_EVENT_ALL, NULL);
}

static void rec_build_buttons(void)
{
    s_btn_left = rec_make_button(s_root, 20, 364, 130, 82,
                                 LV_SYMBOL_PLAY, "回放最新",
                                 rec_left_cb, &s_lbl_left_icon, &s_lbl_left_text);
    s_btn_center = rec_make_button(s_root, 165, 364, 130, 82,
                                   "REC", "开始录音",
                                   rec_center_cb, &s_lbl_center_icon, &s_lbl_center_text);
    s_btn_right = rec_make_button(s_root, 310, 364, 130, 82,
                                  LV_SYMBOL_LIST, "录音列表",
                                  rec_open_list_cb, NULL, NULL);

    /* 主按钮的图标和文案使用角色 0 的纸色；各状态颜色由刷新函数更新。 */
    lv_obj_set_style_bg_color(s_btn_center, rec_col(3), 0);
    lv_obj_set_style_border_width(s_btn_center, 0, 0);
    lv_obj_set_style_text_color(s_lbl_center_icon, rec_col(0), 0);
    lv_obj_set_style_text_color(s_lbl_center_text, rec_col(0), 0);
    rec_set_left_enabled(false);
}

static void rec_build_list_panel(void)
{
    s_list_panel = rec_border_box(s_root, 20, 86, 420, 360);
    lv_obj_set_style_border_width(s_list_panel, 2, 0);

    lv_obj_t *title = rec_label(s_list_panel, 12, 10, 180, "录音列表",
                                harmonia_font_cjk(), 2, LV_TEXT_ALIGN_LEFT);
    rec_scale_body(title);
    s_lbl_list_count = rec_label(s_list_panel, 170, 12, 90, "0 条",
                                 harmonia_font_cjk(), 5, LV_TEXT_ALIGN_RIGHT);
    lv_obj_set_style_transform_zoom(s_lbl_list_count, 230, 0);
    lv_obj_set_style_transform_pivot_x(s_lbl_list_count, 90, 0);
    lv_obj_set_style_transform_pivot_y(s_lbl_list_count, 0, 0);

    lv_obj_t *close = rec_border_box(s_list_panel, 270, 6, 64, 32);
    lv_obj_add_flag(close, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(close, rec_close_list_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *cl = rec_label(close, 0, 5, 64, "关闭",
                             harmonia_font_cjk(), 2, LV_TEXT_ALIGN_CENTER);
    rec_scale_body(cl);
    lv_obj_set_style_transform_pivot_x(cl, 32, 0);
    lv_obj_set_style_transform_zoom(cl, 260, 0);

    rec_rect(s_list_panel, 0, 44, 416, 2, 2, LV_OPA_COVER);
    s_list_cont = lv_obj_create(s_list_panel);
    lv_obj_remove_style_all(s_list_cont);
    lv_obj_set_pos(s_list_cont, 12, 50);
    lv_obj_set_size(s_list_cont, 392, 300);
    lv_obj_set_style_bg_opa(s_list_cont, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_row(s_list_cont, 0, 0);
    lv_obj_set_style_pad_all(s_list_cont, 0, 0);
    lv_obj_set_flex_flow(s_list_cont, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_list_cont, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_scroll_dir(s_list_cont, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_list_cont, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_add_flag(s_list_cont, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_add_flag(s_list_panel, LV_OBJ_FLAG_HIDDEN);
}

static void rec_build_once(void)
{
    if (s_built) {
        return;
    }

    s_root = rec_rect(lv_screen_active(), 0, 0, REC_UI_W, REC_UI_H, 0, LV_OPA_COVER);
    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    /* 根必须可点：全屏层负责拦住底层九宫格的点击，空白区域不能穿透。 */
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *title = rec_label(s_root, 20, 7, 260, "录音机",
                                harmonia_font_cjk(), 2, LV_TEXT_ALIGN_LEFT);
    rec_scale_title(title);
    rec_label(s_root, 21, 45, 260, "ENCLAVE RECORDER",
              &lv_font_montserrat_14, 4, LV_TEXT_ALIGN_LEFT);

    lv_obj_t *back = rec_border_box(s_root, 288, 12, 154, 44);
    lv_obj_set_style_border_width(back, 2, 0);
    lv_obj_add_flag(back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(back, rec_back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *bl = rec_label(back, 0, 9, 154, "返回",
                             harmonia_font_cjk(), 2, LV_TEXT_ALIGN_CENTER);
    lv_obj_set_style_transform_zoom(bl, 320, 0);
    lv_obj_set_style_transform_pivot_x(bl, 77, 0);
    lv_obj_set_style_transform_pivot_y(bl, 10, 0);

    rec_rect(s_root, 0, 78, REC_UI_W, 2, 2, LV_OPA_COVER);
    rec_build_status_panel();
    rec_build_meter_panel();
    rec_build_buttons();
    rec_build_list_panel();

    s_timer = lv_timer_create(rec_ui_tick_cb, 50, NULL);
    s_built = true;
    s_bars_active = false;
    for (int i = 0; i < REC_UI_BAR_COUNT; i++) {
        s_bar_heights[i] = 4;
    }
    ESP_LOGI(TAG, "录音机界面已创建（Harmonia 主题）");
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                             */
/* ------------------------------------------------------------------ */

void harmonia_recorder_ui_open(void)
{
    rec_build_once();
    harmonia_recorder_save_event_t stale;
    while (harmonia_recorder_take_save_event(&stale)) {
    }
    s_visible = true;
    s_close_pending = false;
    s_stop_pending = false;
    s_seeking = false;
    s_list_visible = false;
    lv_obj_add_flag(s_list_panel, LV_OBJ_FLAG_HIDDEN);
    rec_refresh_items();
    s_last_text_timer[0] = '\0';
    rec_ui_tick_cb(NULL);
    lv_obj_move_foreground(s_root);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_HIDDEN);
    ESP_LOGI(TAG, "打开录音机界面，已有 %d 条录音", s_item_count);
}

bool harmonia_recorder_ui_is_open(void)
{
    return s_visible;
}

void harmonia_recorder_ui_shutdown(void)
{
    harmonia_recorder_status_t st;
    harmonia_recorder_get_status(&st);
    if (st.mode == HARMONIA_REC_MODE_RECORDING ||
        st.mode == HARMONIA_REC_MODE_REC_PAUSED) {
        harmonia_recorder_stop_recording();
    } else if (st.mode == HARMONIA_REC_MODE_PLAYING ||
               st.mode == HARMONIA_REC_MODE_PLAY_PAUSED) {
        harmonia_recorder_stop_playback();
    }
    if (st.mode != HARMONIA_REC_MODE_IDLE) {
        if (!harmonia_recorder_wait_idle(1500)) {
            ESP_LOGW(TAG, "关闭录音机时后台任务未在 1500ms 内结束");
        }
    }
    harmonia_recorder_save_event_t stale;
    while (harmonia_recorder_take_save_event(&stale)) {
    }
    if (s_built) {
        rec_close_now();
    }
}
