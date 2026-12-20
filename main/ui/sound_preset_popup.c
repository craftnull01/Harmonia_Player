// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

#include "ui/sound_preset_popup.h"

#include "core/fonts/system_font.h"
#include "core/hardware/audio/sound_preset.h"
#include "core/hardware/display.h"
#include "core/storage/config_store.h"
#include "ui/toast.h"

#include <stdint.h>

#include "esp_log.h"
#include "lvgl.h"

static const char *TAG = "sound_preset_ui";

/* ------------------------------------------------------------------ */
/* 面板几何与配色（与 ui/eq_popup.c / ui/audio_output_popup.c 同款）      */
/* ------------------------------------------------------------------ */

#define SP_SCREEN_W   EXAMPLE_LCD_H_RES
#define SP_SCREEN_H   EXAMPLE_LCD_V_RES
#define SP_PANEL_W    380
#define SP_ROW_H      52
#define SP_ROW_GAP    8
#define SP_PAD        14
#define SP_TITLE_GAP  12
#define SP_HINT_H     34

#define SP_BG         lv_color_hex(0x141414)
#define SP_ROW_BG     lv_color_hex(0x1E1E1E)
#define SP_PRESS      lv_color_hex(0xFFC000)
#define SP_TEXT       lv_color_white()
#define SP_HL         lv_palette_main(LV_PALETTE_YELLOW)
#define SP_DIM        lv_palette_main(LV_PALETTE_GREY)

static lv_obj_t *s_root    = NULL;
static lv_obj_t *s_list    = NULL;
static lv_obj_t *s_rows[SOUND_PRESET_COUNT] = { NULL };
static bool      s_visible = false;

/* 当前选中项高亮（0~2；0xFF = 未选内置方案，此时没有任何行高亮） */
static void sp_refresh(void)
{
    const uint8_t cur = config_store_get_sound_preset();
    for (uint8_t i = 0; i < SOUND_PRESET_COUNT; i++) {
        if (s_rows[i] == NULL) {
            continue;
        }
        lv_obj_t *lbl = lv_obj_get_child(s_rows[i], 0);
        if (lbl != NULL) {
            lv_obj_set_style_text_color(lbl, (i == cur) ? SP_HL : SP_TEXT, 0);
        }
    }
}

/* 行点击：应用并关闭（与 eq_popup 的"选完即走"一致） */
static void sp_row_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) {
        return;
    }
    const uint8_t idx = (uint8_t)(uintptr_t)lv_event_get_user_data(e);
    if (sound_preset_apply(idx) != ESP_OK) {
        ui_toast_show("音效方案切换失败");
        return;
    }
    const char *name = sound_preset_name(idx);
    ui_toast_show(name != NULL ? name : "已切换");
    sp_refresh();
    sound_preset_popup_hide();
    ESP_LOGI(TAG, "sound preset -> %u", (unsigned)idx);
}

static void sp_bg_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) {
        return;
    }
    if (lv_event_get_target(e) == s_root) {
        sound_preset_popup_hide();
    }
}

static lv_obj_t *sp_row_add(lv_obj_t *list, const char *text, uint8_t idx)
{
    lv_obj_t *row = lv_obj_create(list);
    lv_obj_set_size(row, SP_PANEL_W - SP_PAD * 2, SP_ROW_H);
    lv_obj_set_style_bg_color(row, SP_ROW_BG, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(row, 10, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_bg_color(row, SP_PRESS, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(row, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_left(row, 16, 0);
    lv_obj_set_style_pad_right(row, 16, 0);
    lv_obj_add_event_cb(row, sp_row_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)idx);

    lv_obj_t *lbl = lv_label_create(row);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(lbl, SP_TEXT, 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
    lv_obj_set_flex_grow(lbl, 1);
    return row;
}

static void sp_build(void)
{
    s_root = lv_obj_create(lv_layer_top());
    lv_obj_set_pos(s_root, 0, 0);
    lv_obj_set_size(s_root, SP_SCREEN_W, SP_SCREEN_H);
    lv_obj_set_style_bg_color(s_root, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_50, 0);
    lv_obj_set_style_border_width(s_root, 0, 0);
    lv_obj_set_style_pad_all(s_root, 0, 0);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(s_root, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(s_root, sp_bg_cb, LV_EVENT_CLICKED, NULL);

    const int list_h = SOUND_PRESET_COUNT * SP_ROW_H + (SOUND_PRESET_COUNT - 1) * SP_ROW_GAP;
    const int panel_h = SP_PAD * 2 + 24 + SP_TITLE_GAP + list_h + SP_HINT_H;

    lv_obj_t *panel = lv_obj_create(s_root);
    lv_obj_set_size(panel, SP_PANEL_W, panel_h);
    lv_obj_set_pos(panel, (SP_SCREEN_W - SP_PANEL_W) / 2,
                   (SP_SCREEN_H - panel_h) / 2);
    lv_obj_set_style_bg_color(panel, SP_BG, 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(panel, 14, 0);
    lv_obj_set_style_border_width(panel, 0, 0);
    lv_obj_set_style_pad_all(panel, SP_PAD, 0);
    lv_obj_set_style_pad_top(panel, 16, 0);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(panel, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(panel, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(panel, SP_ROW_GAP, 0);

    lv_obj_t *title = lv_label_create(panel);
    lv_label_set_text(title, "音效方案");
    lv_obj_set_style_text_font(title, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(title, SP_TEXT, 0);

    s_list = lv_obj_create(panel);
    lv_obj_set_size(s_list, SP_PANEL_W - SP_PAD * 2, list_h);
    lv_obj_set_style_bg_opa(s_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_list, 0, 0);
    lv_obj_set_style_pad_all(s_list, 0, 0);
    lv_obj_set_style_pad_row(s_list, SP_ROW_GAP, 0);
    lv_obj_clear_flag(s_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(s_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);

    for (uint8_t i = 0; i < SOUND_PRESET_COUNT; i++) {
        s_rows[i] = sp_row_add(s_list, sound_preset_name(i), i);
    }

    lv_obj_t *hint = lv_label_create(panel);
    lv_label_set_text(hint, "点按立即生效；只改听感，不动硬件");
    lv_obj_set_style_text_font(hint, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(hint, SP_DIM, 0);
    lv_obj_set_width(hint, SP_PANEL_W - SP_PAD * 2);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);

    sp_refresh();
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
}

void sound_preset_popup_toggle(void)
{
    if (s_root == NULL) {
        sp_build();
    }
    if (s_visible) {
        sound_preset_popup_hide();
        return;
    }
    sp_refresh();
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_root);
    s_visible = true;
    ESP_LOGI(TAG, "popup shown (preset=%u)",
             (unsigned)config_store_get_sound_preset());
}

void sound_preset_popup_hide(void)
{
    if (s_root != NULL) {
        lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
    }
    s_visible = false;
}
