// SPDX-FileCopyrightText: 2026 ZYFDroid
// SPDX-License-Identifier: Unlicense

/*
 * Harmonia 统一开/关控件
 *
 * 参考稿：35×17 的方角轨道内放 10×10 的方角滑块，不使用图片、圆角或阴影。
 *   开：信号橙实心轨道，纸白色滑块靠右（距右缘 5px）；
 *   关：纸底 + 1px 墨线空心轨道，墨色滑块靠左（距左缘 3px）。
 * 轨道和滑块是根容器的两个平级子对象：这样开关描边不会改变 LVGL 子对象
 * 的坐标原点，10×10 滑块在两种状态下都能保持 y=3 的精确像素对齐。
 * 配色跟随 Harmonia 全局主题；夜墨主题用浅墨描边，保证关闭态仍有足够对比。
 */

#include "ui/harmonia_toggle.h"

#include <stdint.h>

#include "ui/harmonia_settings.h"

#define HT_KNOB_SIZE       10
#define HT_KNOB_Y           3
#define HT_KNOB_OFF_X       3
#define HT_KNOB_ON_X       20
#define HT_KNOB_ON_COLOR  0xFAFAF7u

static lv_obj_t *ht_box(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static void ht_apply(lv_obj_t *toggle, bool on)
{
    lv_obj_t *track = lv_obj_get_child(toggle, 0);
    lv_obj_t *knob = lv_obj_get_child(toggle, 1);
    if (track == NULL || knob == NULL) {
        return;
    }

    uint32_t ink = harmonia_theme_color(2);
    uint32_t orange = harmonia_theme_color(3);
    if (on) {
        lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(track, lv_color_hex(orange), 0);
        lv_obj_set_style_border_width(track, 0, 0);
        lv_obj_set_style_bg_color(knob, lv_color_hex(HT_KNOB_ON_COLOR), 0);
        lv_obj_set_pos(knob, HT_KNOB_ON_X, HT_KNOB_Y);
    } else {
        lv_obj_set_style_bg_opa(track, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(track, 1, 0);
        lv_obj_set_style_border_color(track, lv_color_hex(ink), 0);
        lv_obj_set_style_bg_color(knob, lv_color_hex(ink), 0);
        lv_obj_set_pos(knob, HT_KNOB_OFF_X, HT_KNOB_Y);
    }
}

lv_obj_t *harmonia_toggle_create(lv_obj_t *parent, int x, int y, bool on)
{
    if (parent == NULL) {
        return NULL;
    }

    lv_obj_t *root = ht_box(parent, x, y, HARMONIA_TOGGLE_WIDTH, HARMONIA_TOGGLE_HEIGHT);
    lv_obj_t *track = ht_box(root, 0, 0, HARMONIA_TOGGLE_WIDTH, HARMONIA_TOGGLE_HEIGHT);
    lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);

    lv_obj_t *knob = lv_obj_create(root);
    lv_obj_remove_style_all(knob);
    lv_obj_set_size(knob, HT_KNOB_SIZE, HT_KNOB_SIZE);
    lv_obj_set_style_bg_opa(knob, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(knob, 0, 0);
    lv_obj_set_style_radius(knob, 0, 0);
    lv_obj_remove_flag(knob, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(knob, LV_OBJ_FLAG_SCROLLABLE);

    if (on) {
        lv_obj_add_state(root, LV_STATE_CHECKED);
    }
    ht_apply(root, on);
    return root;
}

void harmonia_toggle_set_state(lv_obj_t *toggle, bool on)
{
    if (toggle == NULL) {
        return;
    }
    if (lv_obj_has_state(toggle, LV_STATE_CHECKED) == on) {
        return;
    }
    if (on) {
        lv_obj_add_state(toggle, LV_STATE_CHECKED);
    } else {
        lv_obj_remove_state(toggle, LV_STATE_CHECKED);
    }
    ht_apply(toggle, on);
}
