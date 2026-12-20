#include "ui/confirm_dialog.h"

#include <string.h>

#include "core/fonts/system_font.h"
#include "core/hardware/display.h"

#include "esp_log.h"
#include "lvgl.h"

static const char *TAG = "confirm_dialog";

/* ------------------------------------------------------------------ */
/* 布局与配色（与「更多功能」弹窗原实现逐像素一致）                      */
/* ------------------------------------------------------------------ */

#define DLG_PANEL_W     400        /* 面板宽 */
#define DLG_BODY_W      348        /* 正文宽（面板留 26px 左右边距） */
#define DLG_BTN_W       150
#define DLG_BTN_H       48
#define DLG_BTN_GAP_HALF 82        /* 两个按钮的水平中心各偏移 ±82px */
#define DLG_BTN_BOTTOM  22         /* 按钮底边到面板底边 */

/* 面板高度分段：标题区 78（标题顶边距 22 + 24px 行高 + 留白）
   + 正文 行数×32 + 与按钮的间隙 12 + 按钮区 70（48 + 22） */
#define DLG_TITLE_AREA_H 78
#define DLG_LINE_H       32
#define DLG_BODY_GAP     12
#define DLG_BTN_AREA_H   (DLG_BTN_H + DLG_BTN_BOTTOM)

#define DLG_PANEL_COLOR  lv_color_hex(0x1E1E1E)   /* 深灰面板（同列表卡片） */
#define DLG_BTN_COLOR    lv_color_hex(0x333333)   /* 取消按钮 */
#define DLG_BTN_ACCENT   lv_color_hex(0xFFC000)   /* 确认按钮（黄，同九宫格按下态） */

/* ------------------------------------------------------------------ */
/* 状态                                                                */
/* ------------------------------------------------------------------ */

static lv_obj_t *s_confirm_mask = NULL;   /* 确认弹窗根（遮罩）；NULL = 没显示 */
static lv_obj_t *s_busy_layer = NULL;     /* 加载层根；NULL = 没显示 */
static lv_obj_t *s_busy_label = NULL;

/* 当前弹窗的确认动作：LVGL 的 user_data 只有一个槽位，而这里要传
   "函数指针 + 它的参数"两样东西。同一时刻只允许一个弹窗（s_confirm_mask
   判重），所以一份静态槽位就够，不必动态分配。 */
static ui_confirm_ok_cb_t s_ok_cb = NULL;
static void *s_ok_arg = NULL;

/* ------------------------------------------------------------------ */
/* 确认弹窗                                                            */
/* ------------------------------------------------------------------ */

/* 弹窗按钮（150x48，底部对齐；accent = 黄底黑字） */
static lv_obj_t *dlg_btn_create(lv_obj_t *parent, const char *text,
                                int32_t x_ofs, bool accent)
{
    lv_obj_t *btn = lv_obj_create(parent);
    lv_obj_set_size(btn, DLG_BTN_W, DLG_BTN_H);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, x_ofs, -DLG_BTN_BOTTOM);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, accent ? DLG_BTN_ACCENT : DLG_BTN_COLOR, 0);
    lv_obj_set_style_bg_color(btn, lv_palette_darken(LV_PALETTE_GREY, 2),
                              LV_STATE_PRESSED);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(btn, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(lbl, accent ? lv_color_black() : lv_color_white(), 0);
    lv_obj_center(lbl);
    return btn;
}

void ui_confirm_close(void)
{
    s_ok_cb = NULL;
    s_ok_arg = NULL;
    if (s_confirm_mask != NULL) {
        lv_obj_del(s_confirm_mask);
        s_confirm_mask = NULL;
    }
}

static void dlg_cancel_cb(lv_event_t *e)
{
    (void)e;
    ui_confirm_close();
}

/* 点确认：先关闭弹窗，再执行动作（动作里可能重启 —— 弹窗必须先消失，
   否则遮罩会作为"最后一帧"留在屏幕上） */
static void dlg_ok_cb(lv_event_t *e)
{
    (void)e;
    ui_confirm_ok_cb_t cb = s_ok_cb;
    void *arg = s_ok_arg;
    s_ok_cb = NULL;
    s_ok_arg = NULL;
    ui_confirm_close();
    if (cb != NULL) {
        cb(arg);
    }
}

/* 点遮罩空白处 = 取消 */
static void dlg_mask_cb(lv_event_t *e)
{
    (void)e;
    ui_confirm_close();
}

/* 被别处删除时清掉指针，避免悬垂 */
static void dlg_delete_cb(lv_event_t *e)
{
    (void)e;
    s_confirm_mask = NULL;
}

/* 正文行数（按 '\n' 数 + 1）：用于算面板高度 */
static int32_t dlg_body_lines(const char *body)
{
    if (body == NULL || body[0] == '\0') {
        return 1;
    }
    int32_t lines = 1;
    for (const char *p = body; *p != '\0'; p++) {
        if (*p == '\n') {
            lines++;
        }
    }
    return lines;
}

void ui_confirm_show(const ui_confirm_cfg_t *cfg)
{
    if (cfg == NULL || s_confirm_mask != NULL) {
        return;
    }

    const int32_t lines = dlg_body_lines(cfg->body);
    const int32_t panel_h = DLG_TITLE_AREA_H + lines * DLG_LINE_H +
                            DLG_BODY_GAP + DLG_BTN_AREA_H;

    lv_obj_t *mask = lv_obj_create(lv_layer_top());
    lv_obj_set_size(mask, EXAMPLE_LCD_H_RES, EXAMPLE_LCD_V_RES);
    lv_obj_set_pos(mask, 0, 0);
    lv_obj_set_style_bg_color(mask, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(mask, LV_OPA_60, 0);
    lv_obj_set_style_border_width(mask, 0, 0);
    lv_obj_set_style_radius(mask, 0, 0);
    lv_obj_set_style_pad_all(mask, 0, 0);
    lv_obj_clear_flag(mask, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(mask, dlg_mask_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(mask, dlg_delete_cb, LV_EVENT_DELETE, NULL);

    lv_obj_t *panel = lv_obj_create(mask);
    lv_obj_set_size(panel, DLG_PANEL_W, panel_h);
    lv_obj_center(panel);
    lv_obj_set_style_bg_color(panel, DLG_PANEL_COLOR, 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(panel, 16, 0);
    lv_obj_set_style_border_width(panel, 0, 0);
    lv_obj_set_style_pad_all(panel, 0, 0);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_CLICKABLE);   /* 吞掉点击，不传给遮罩 */

    lv_obj_t *title = lv_label_create(panel);
    lv_label_set_text(title, cfg->title != NULL ? cfg->title : "");
    lv_obj_set_style_text_font(title, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 22);

    lv_obj_t *body = lv_label_create(panel);
    lv_obj_set_style_text_font(body, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(body, lv_palette_main(LV_PALETTE_GREY), 0);
    lv_obj_set_style_text_align(body, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(body, DLG_BODY_W);
    lv_label_set_text(body, cfg->body != NULL ? cfg->body : "");
    lv_obj_align(body, LV_ALIGN_TOP_MID, 0, DLG_TITLE_AREA_H);

    lv_obj_t *cancel = dlg_btn_create(panel,
                                      cfg->cancel_text != NULL ? cfg->cancel_text
                                                               : "取消",
                                      -DLG_BTN_GAP_HALF, false);
    lv_obj_add_event_cb(cancel, dlg_cancel_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *ok = dlg_btn_create(panel, cfg->ok_text != NULL ? cfg->ok_text : "确定",
                                  DLG_BTN_GAP_HALF, true);
    lv_obj_add_event_cb(ok, dlg_ok_cb, LV_EVENT_CLICKED, NULL);

    s_confirm_mask = mask;
    s_ok_cb = cfg->ok_cb;
    s_ok_arg = cfg->arg;

    ESP_LOGI(TAG, "confirm dialog: %s", cfg->title != NULL ? cfg->title : "");
}

/* ------------------------------------------------------------------ */
/* 加载层                                                              */
/* ------------------------------------------------------------------ */

void ui_busy_show(const char *text)
{
    if (s_busy_layer == NULL) {
        /* 全屏不透明黑底：盖住一切（含状态栏/Toast） */
        s_busy_layer = lv_obj_create(lv_layer_top());
        lv_obj_set_size(s_busy_layer, EXAMPLE_LCD_H_RES, EXAMPLE_LCD_V_RES);
        lv_obj_set_pos(s_busy_layer, 0, 0);
        lv_obj_set_style_bg_color(s_busy_layer, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(s_busy_layer, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(s_busy_layer, 0, 0);
        lv_obj_set_style_radius(s_busy_layer, 0, 0);
        lv_obj_set_style_pad_all(s_busy_layer, 0, 0);
        lv_obj_clear_flag(s_busy_layer, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(s_busy_layer, LV_OBJ_FLAG_CLICKABLE);   /* 吞掉触摸 */

        /* 转圈：居中偏上，下面跟一行提示文字 */
        lv_obj_t *sp = lv_spinner_create(s_busy_layer);
        lv_obj_set_size(sp, 72, 72);
        lv_obj_align(sp, LV_ALIGN_CENTER, 0, -40);
        lv_obj_set_style_arc_width(sp, 6, LV_PART_MAIN);
        lv_obj_set_style_arc_width(sp, 6, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(sp, lv_color_hex(0x333333), LV_PART_MAIN);
        lv_obj_set_style_arc_color(sp, lv_color_hex(0xFFC000), LV_PART_INDICATOR);
        lv_obj_remove_flag(sp, LV_OBJ_FLAG_CLICKABLE);

        s_busy_label = lv_label_create(s_busy_layer);
        lv_label_set_text(s_busy_label, "请稍候…");
        lv_obj_set_style_text_font(s_busy_label, UI_SYSTEM_FONT, 0);
        lv_obj_set_style_text_color(s_busy_label, lv_color_white(), 0);
        lv_obj_align(s_busy_label, LV_ALIGN_CENTER, 0, 40);
    }

    if (s_busy_label != NULL && text != NULL) {
        lv_label_set_text(s_busy_label, text);
    }
    lv_obj_move_foreground(s_busy_layer);
    ESP_LOGI(TAG, "busy: %s", text != NULL ? text : "请稍候…");
}
