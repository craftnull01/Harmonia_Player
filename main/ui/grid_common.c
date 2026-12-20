#include "ui/grid_common.h"

#include "core/fonts/system_font.h"

#include "lvgl.h"

/* 九宫格几何与配色见 ui/grid_common.h（数值来自播放器第 4 页，两处共用） */

lv_obj_t *ui_grid_card_create(lv_obj_t *parent)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_pos(card, UI_GRID_CARD_X, UI_GRID_CARD_Y);
    lv_obj_set_size(card, UI_GRID_CARD_W, UI_GRID_CARD_H);
    lv_obj_set_style_bg_color(card, UI_CARD_COLOR, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, UI_GRID_CARD_RADIUS, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 0, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(card, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_CLICKABLE);
    return card;
}

lv_obj_t *ui_grid_create(lv_obj_t *card)
{
    lv_obj_t *grid = lv_obj_create(card);
    lv_obj_set_size(grid, LV_PCT(100), LV_PCT(100));
    lv_obj_set_pos(grid, 0, 0);
    lv_obj_set_style_bg_opa(grid, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(grid, 0, 0);
    lv_obj_set_style_pad_all(grid, 0, 0);
    lv_obj_clear_flag(grid, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(grid, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(grid, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START,
                          LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_left(grid, UI_GRID_PAD_SIDE, 0);
    lv_obj_set_style_pad_right(grid, UI_GRID_PAD_SIDE, 0);
    lv_obj_set_style_pad_top(grid, UI_GRID_PAD_TOP, 0);
    lv_obj_set_style_pad_bottom(grid, UI_GRID_PAD_BOT, 0);
    lv_obj_set_style_pad_row(grid, UI_GRID_GAP, 0);
    lv_obj_set_style_pad_column(grid, UI_GRID_GAP, 0);
    return grid;
}

lv_obj_t *ui_grid_cell_create(lv_obj_t *grid)
{
    lv_obj_t *cell = lv_obj_create(grid);
    lv_obj_set_size(cell, UI_GRID_CELL_W, UI_GRID_CELL_H);

    /* 默认透明：无背景、无边框；按下时黄色背景 */
    lv_obj_set_style_bg_opa(cell, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(cell, 0, 0);
    lv_obj_set_style_radius(cell, 12, 0);
    lv_obj_set_style_bg_color(cell, UI_GRID_PRESS_COLOR, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(cell, LV_OPA_COVER, LV_STATE_PRESSED);

    /* 内容纵向排列居中（图标在上，文字在下） */
    lv_obj_set_flex_flow(cell, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(cell, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(cell, 4, 0);
    lv_obj_set_style_pad_all(cell, 0, 0);
    lv_obj_clear_flag(cell, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(cell, LV_SCROLLBAR_MODE_OFF);
    return cell;
}

/* 图标区（固定 48×48）：所有格子都用它包图标，保证图标区高度一致、
   图标与文字的基线在各格子间完全对齐。 */
static lv_obj_t *grid_icon_area_create(lv_obj_t *cell)
{
    lv_obj_t *area = lv_obj_create(cell);
    lv_obj_set_size(area, UI_GRID_ICON_W, UI_GRID_ICON_H);
    lv_obj_set_style_bg_opa(area, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(area, 0, 0);
    lv_obj_set_style_pad_all(area, 0, 0);
    lv_obj_clear_flag(area, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(area, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_flex_flow(area, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(area, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(area, LV_OBJ_FLAG_CLICKABLE);   /* 点击穿透到格子 */
    return area;
}

lv_obj_t *ui_grid_cell_icon(lv_obj_t *cell, const char *icon,
                            const lv_font_t *font)
{
    lv_obj_t *lbl = lv_label_create(grid_icon_area_create(cell));
    lv_label_set_text(lbl, icon);
    lv_obj_set_style_text_font(lbl, font != NULL ? font : UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    return lbl;
}

lv_obj_t *ui_grid_cell_text(lv_obj_t *cell, const char *text,
                            lv_coord_t letter_space)
{
    lv_obj_t *lbl = lv_label_create(cell);
    lv_label_set_text(lbl, text != NULL ? text : "");
    lv_obj_set_style_text_font(lbl, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    if (letter_space != 0) {
        lv_obj_set_style_text_letter_space(lbl, letter_space, 0);
    }
    return lbl;
}

lv_obj_t *ui_grid_cell_status(lv_obj_t *cell, bool ascii)
{
    lv_obj_t *st = lv_label_create(cell);
    lv_obj_set_style_text_font(st, ascii ? &lv_font_montserrat_24 : UI_SYSTEM_FONT,
                               0);
    lv_obj_set_style_text_color(st, lv_color_white(), 0);
    return st;
}

void ui_grid_cell_set_dimmed(lv_obj_t *cell, bool dimmed)
{
    if (cell == NULL) {
        return;
    }
    /* 整个格子（含子对象）统一降透明度 = "禁用"视觉；按压高亮仍保留，
       因为点击仍要能收到（弹"已进入某模式"提示）。 */
    lv_obj_set_style_opa(cell, dimmed ? LV_OPA_50 : LV_OPA_COVER, 0);
}
