#include "ui/inner_world_play.h"

#include <stdio.h>
#include <string.h>

#include "core/hardware/display.h"
#include "core/system/usb_uac.h"
#include "ui/harmonia_fonts/harmonia_fonts.h"
#include "ui/harmonia_settings.h"

#include "esp_log.h"
#include "lvgl.h"

static const char *TAG = "iw_play";

/*
 * 安全飞地第二页（USB 声卡状态页）
 *
 * 2026-12 起全屏统一到 Harmonia 暖纸 / 夜墨主题：沿用「播放设置」的
 * 标题、细分隔线、1.5 倍黑色行文字与右对齐黑色读数。DAC 模式由电脑
 * 控制播放，本机不再绘制不可用的旧播放控制按钮。
 */

#define IWP_PAD_X 20
#define IWP_ROW_H 54

static lv_obj_t *s_page = NULL;   /* 第 2 页容器 */
static lv_obj_t *s_title = NULL;  /* 顶部中文标题 */
static lv_obj_t *s_sub = NULL;    /* 连接状态（未连接 / 已连接 / 48000 24bit） */
static iw_mode_t s_mode = IW_MODE_NONE;

static inline lv_color_t iw_col(uint8_t role)
{
    return lv_color_hex(harmonia_theme_color(role));
}

static void iwp_rect(lv_obj_t *p, int x, int y, int w, int h, uint8_t role)
{
    lv_obj_t *o = lv_obj_create(p);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, iw_col(role), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
}

static lv_obj_t *iwp_label(lv_obj_t *p, int x, int y, int w,
                           const char *text, const lv_font_t *font,
                           uint8_t role, lv_text_align_t align)
{
    lv_obj_t *o = lv_label_create(p);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_width(o, w);
    lv_obj_set_height(o, LV_SIZE_CONTENT);
    lv_obj_set_style_text_font(o, font, 0);
    lv_obj_set_style_text_color(o, iw_col(role), 0);
    lv_obj_set_style_text_align(o, align, 0);
    lv_obj_set_style_text_line_space(o, 1, 0);
    lv_label_set_long_mode(o, LV_LABEL_LONG_WRAP);
    lv_label_set_text(o, text != NULL ? text : "");
    return o;
}

/* 与播放设置一致：左值以左上为锚，右值以右上为锚，避免放大后越界。 */
static void iwp_scale_item_label(lv_obj_t *label, bool right_anchor)
{
    if (label == NULL) {
        return;
    }
    lv_obj_set_style_transform_zoom(label, 384, 0);
    lv_obj_set_style_transform_pivot_x(label, right_anchor ? 250 : 0, 0);
    lv_obj_set_style_transform_pivot_y(label, 0, 0);
}

static void iwp_row(int y, int h, const char *name, const char *value)
{
    lv_obj_t *left = iwp_label(s_page, IWP_PAD_X, y + (h - 30) / 2, 190,
                               name, harmonia_font_cjk(), 2, LV_TEXT_ALIGN_LEFT);
    iwp_scale_item_label(left, false);
    lv_obj_t *right = iwp_label(s_page, 186, y + (h - 30) / 2, 250,
                                value, harmonia_font_cjk(), 2, LV_TEXT_ALIGN_RIGHT);
    iwp_scale_item_label(right, true);
    iwp_rect(s_page, IWP_PAD_X, y + h - 1, EXAMPLE_LCD_H_RES - 2 * IWP_PAD_X, 1, 1);
}

/* ------------------------------------------------------------------ */
/* 模式切换 / 500ms 刷新                                                */
/* ------------------------------------------------------------------ */

void inner_world_play_set_mode(iw_mode_t mode)
{
    s_mode = mode;
    if (s_page == NULL) {
        return;
    }

    switch (mode) {
    case IW_MODE_UAC:
        lv_label_set_text(s_title, "USB声卡");
        lv_label_set_text(s_sub, "未连接");
        break;
    default:
        lv_label_set_text(s_title, "USB声卡");
        lv_label_set_text(s_sub, "待机");
        break;
    }
    inner_world_play_refresh();
}

/* USB 声卡模式：状态只有三种（沿用协议层已有定义）：
   未连接（主机没挂载）/ 已连接（挂载了但没开流）/ 48000 24bit（正在播放）。 */
static void play_refresh_uac(void)
{
    const char *sub;
    if (!usb_uac_is_active() || !usb_uac_host_mounted()) {
        sub = "未连接";
    } else if (!usb_uac_is_streaming()) {
        sub = "已连接";
    } else {
        sub = "48000 24bit";   /* UAC 固定 48 kHz / 24 bit 立体声（见 usb_uac.c） */
    }
    if (strcmp(lv_label_get_text(s_sub), sub) != 0) {
        lv_label_set_text(s_sub, sub);
    }
}

void inner_world_play_refresh(void)
{
    if (s_page == NULL) {
        return;
    }
    switch (s_mode) {
    case IW_MODE_UAC:
        play_refresh_uac();
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* 页面创建                                                            */
/* ------------------------------------------------------------------ */

lv_obj_t *inner_world_play_page_create(lv_obj_t *tv)
{
    if (s_page != NULL) {
        return s_page;
    }

    lv_obj_t *page = lv_tabview_add_tab(tv, "");
    /* 不能 remove_style_all：tabview_add_tab 用局部样式给页面设了 100%×100%，
       删掉整份样式会让页面退化成默认宽度，两页内容在屏幕左侧重叠。 */
    lv_obj_set_style_bg_color(page, iw_col(0), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(page, 0, 0);
    lv_obj_set_style_radius(page, 0, 0);
    lv_obj_set_style_pad_all(page, 0, 0);
    lv_obj_clear_flag(page, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(page, LV_SCROLLBAR_MODE_OFF);
    s_page = page;

    /* 当前连接状态放在标题区下方，作为整个页面的主读数。 */
    lv_obj_t *header_title = iwp_label(page, IWP_PAD_X, 7, 400, "USB声卡",
                                       harmonia_font_cjk(), 2, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_transform_zoom(header_title, 416, 0);
    lv_obj_set_style_transform_pivot_x(header_title, 0, 0);
    lv_obj_set_style_transform_pivot_y(header_title, 0, 0);
    s_title = header_title;
    iwp_label(page, IWP_PAD_X + 1, 45, 400, "USB AUDIO CLASS 2",
              &lv_font_montserrat_14, 4, LV_TEXT_ALIGN_LEFT);
    iwp_rect(page, 0, 78, EXAMPLE_LCD_H_RES, 2, 2);

    iwp_label(page, IWP_PAD_X, 98, 420, "电脑连接状态",
              harmonia_font_cjk(), 4, LV_TEXT_ALIGN_LEFT);
    s_sub = iwp_label(page, IWP_PAD_X, 124, 420, "待机",
                      harmonia_font_cjk(), 2, LV_TEXT_ALIGN_LEFT);
    iwp_scale_item_label(s_sub, false);
    iwp_rect(page, IWP_PAD_X, 169, 48, 4, 3);
    iwp_rect(page, IWP_PAD_X, 183, EXAMPLE_LCD_H_RES - 2 * IWP_PAD_X, 1, 1);

    iwp_row(188, IWP_ROW_H, "音频格式", "48 kHz / 24 bit");
    iwp_row(188 + IWP_ROW_H, IWP_ROW_H, "声道", "立体声");
    iwp_row(188 + IWP_ROW_H * 2, IWP_ROW_H, "输出芯片", "CS43131");

    iwp_label(page, IWP_PAD_X, 354, 420,
              "由电脑控制播放与音量。\n"
              "音频经 USB 传入后，由 CS43131 直接输出。",
              harmonia_font_cjk(), 4, LV_TEXT_ALIGN_LEFT);

    /* 初始状态：未选择模式（本页只会在切入 USB 声卡时显示）。 */
    inner_world_play_set_mode(IW_MODE_NONE);

    ESP_LOGI(TAG, "USB 声卡状态页已创建（Harmonia 主题）");
    return page;
}
