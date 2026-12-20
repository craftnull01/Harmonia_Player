#include "ui/boot_guide.h"

#include "core/fonts/system_font.h"
#include "core/hardware/display.h"

#include "esp_log.h"
#include "lvgl.h"

static const char *TAG = "boot_guide";

/* ------------------------------------------------------------------ */
/* 布局参数                                                            */
/* ------------------------------------------------------------------ */

#define GUIDE_MARGIN_H       24          /* 正文左右边距 */
#define GUIDE_CONTENT_W      (EXAMPLE_LCD_H_RES - 2 * GUIDE_MARGIN_H)
#define GUIDE_TITLE_Y        16          /* 标题顶边距 */
#define GUIDE_DIVIDER_Y      56          /* 标题下分隔线的 y */
#define GUIDE_BODY_Y         68          /* 正文区顶边距 */
#define GUIDE_BODY_H         320         /* 正文区高度（超长时可竖向滚动） */
#define GUIDE_BODY_LINE_SPACE (-2)       /* 正文行距：24px 字 + 32px 行高，再压 2px */

#define GUIDE_BTN_W          150
#define GUIDE_BTN_H          48
#define GUIDE_BTN_GAP_HALF   82          /* 两个按钮中心各偏移 ±82px */
#define GUIDE_BTN_BOTTOM     12          /* 按钮底边到屏幕底边 */

#define GUIDE_ACCENT         lv_color_hex(0xFFC000)   /* 标题分隔线/小标题/主按钮 */
#define GUIDE_TITLE_COLOR    lv_color_white()
#define GUIDE_TEXT_COLOR     lv_color_hex(0xCCCCCC)   /* 正文浅灰，比纯白柔和 */
#define GUIDE_BTN_COLOR      lv_color_hex(0x333333)   /* 「关闭」按钮 */
#define GUIDE_BTN_PRESSED    lv_color_hex(0x4D4D4D)

/* ------------------------------------------------------------------ */
/* 文案（FUTURE_PLAN 第 61 点要求的原文）                               */
/* ------------------------------------------------------------------ */

static const char *const GUIDE_OPERATION =
    "左右滑动在不同页面之间切换。\n"
    "下拉可以打开控制中心。\n"
    "侧面两个键一起按下可以息屏或者亮屏。\n"
    "更多按键说明请查看设置菜单。";

static const char *const GUIDE_FEATURE =
    "支持音乐播放、蓝牙发射。\n"
    "U盘模式和USB声卡模式在第四页选择「更多功能」中。";

/* ------------------------------------------------------------------ */
/* 状态                                                                */
/* ------------------------------------------------------------------ */

/* 用户点按钮后只调用一次；回调里调用方会删除整个开机 UI 并创建主界面 */
static boot_guide_done_cb_t s_done_cb = NULL;

/* ------------------------------------------------------------------ */
/* 基础控件                                                            */
/* ------------------------------------------------------------------ */

/* 小标题（黄色）/ 正文（浅灰、自动换行）：
   width > 0 时固定宽度并按字符换行；width = 0 时按内容自适应（小标题用）。 */
static lv_obj_t *guide_label_create(lv_obj_t *parent, const char *text,
                                    lv_color_t color, int32_t width)
{
    lv_obj_t *lbl = lv_label_create(parent);
    lv_obj_set_style_text_font(lbl, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(lbl, color, 0);
    if (width > 0) {
        lv_obj_set_width(lbl, width);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_LEFT, 0);
        lv_obj_set_style_text_line_space(lbl, GUIDE_BODY_LINE_SPACE, 0);
    }
    lv_label_set_text(lbl, text);
    return lbl;
}

/* 两段内容之间的透明间隔（用独立对象，避免依赖 flex 的 pad 语义） */
static void guide_spacer_create(lv_obj_t *parent, int32_t height)
{
    lv_obj_t *sp = lv_obj_create(parent);
    lv_obj_set_size(sp, GUIDE_CONTENT_W, height);
    lv_obj_set_style_bg_opa(sp, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(sp, 0, 0);
    lv_obj_set_style_pad_all(sp, 0, 0);
    lv_obj_remove_flag(sp, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(sp, LV_OBJ_FLAG_SCROLLABLE);
}

/* 底部按钮（150×48；accent = 黄底黑字） */
static lv_obj_t *guide_btn_create(lv_obj_t *parent, const char *text,
                                  int32_t x_ofs, bool accent,
                                  lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_obj_create(parent);
    lv_obj_set_size(btn, GUIDE_BTN_W, GUIDE_BTN_H);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, x_ofs, -GUIDE_BTN_BOTTOM);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, accent ? GUIDE_ACCENT : GUIDE_BTN_COLOR, 0);
    lv_obj_set_style_bg_color(btn, accent ? lv_color_hex(0xE0A800)
                                          : GUIDE_BTN_PRESSED,
                              LV_STATE_PRESSED);
    lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(btn, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(lbl, accent ? lv_color_black()
                                            : lv_color_white(), 0);
    lv_obj_center(lbl);

    if (cb != NULL) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    }
    return btn;
}

/* ------------------------------------------------------------------ */
/* 按钮回调                                                            */
/* ------------------------------------------------------------------ */

/* 只把结果交给调用方；本模块不写 NVS、不删父容器（见头文件约定） */
static void guide_finish(bool never_show)
{
    boot_guide_done_cb_t cb = s_done_cb;
    s_done_cb = NULL;
    if (cb != NULL) {
        cb(never_show);
    }
}

static void guide_close_cb(lv_event_t *e)
{
    (void)e;
    ESP_LOGI(TAG, "guide closed (show again next boot)");
    guide_finish(false);
}

static void guide_never_cb(lv_event_t *e)
{
    (void)e;
    ESP_LOGI(TAG, "guide closed (never show again)");
    guide_finish(true);
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                            */
/* ------------------------------------------------------------------ */

void boot_guide_show(lv_obj_t *parent, boot_guide_done_cb_t on_done)
{
    if (parent == NULL || on_done == NULL) {
        return;
    }
    if (s_done_cb != NULL) {
        /* 已经在显示（正常流程不会走到；防御性返回，避免叠两层） */
        return;
    }
    s_done_cb = on_done;

    /* 标题 + 黄色短分隔线 */
    lv_obj_t *title = lv_label_create(parent);
    lv_label_set_text(title, "快速入门说明");
    lv_obj_set_style_text_font(title, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(title, GUIDE_TITLE_COLOR, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, GUIDE_TITLE_Y);

    lv_obj_t *divider = lv_obj_create(parent);
    lv_obj_set_size(divider, 40, 3);
    lv_obj_set_style_bg_color(divider, GUIDE_ACCENT, 0);
    lv_obj_set_style_bg_opa(divider, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(divider, 0, 0);
    lv_obj_set_style_radius(divider, 2, 0);
    lv_obj_remove_flag(divider, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(divider, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(divider, LV_ALIGN_TOP_MID, 0, GUIDE_DIVIDER_Y);

    /* 正文区：固定高度 + 竖向滚动（内容超一屏时可拖动；正常 460×460 下
       两段文字刚好放得下，滚动条不会出现） */
    lv_obj_t *body = lv_obj_create(parent);
    lv_obj_set_pos(body, GUIDE_MARGIN_H, GUIDE_BODY_Y);
    lv_obj_set_size(body, GUIDE_CONTENT_W, GUIDE_BODY_H);
    lv_obj_set_style_bg_opa(body, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(body, 0, 0);
    lv_obj_set_style_radius(body, 0, 0);
    lv_obj_set_style_pad_all(body, 0, 0);
    lv_obj_set_style_pad_row(body, 0, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(body, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(body, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_style_width(body, 4, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(body, lv_color_hex(0x666666), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(body, LV_OPA_COVER, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(body, 2, LV_PART_SCROLLBAR);

    guide_label_create(body, "操作说明：", GUIDE_ACCENT, 0);
    guide_label_create(body, GUIDE_OPERATION, GUIDE_TEXT_COLOR,
                       GUIDE_CONTENT_W - 8);
    guide_spacer_create(body, 10);
    guide_label_create(body, "功能说明：", GUIDE_ACCENT, 0);
    guide_label_create(body, GUIDE_FEATURE, GUIDE_TEXT_COLOR,
                       GUIDE_CONTENT_W - 8);

    /* 底部两个按钮：关闭（黄，主操作=继续进入播放器）/ 不再提示（灰） */
    guide_btn_create(parent, "关闭", -GUIDE_BTN_GAP_HALF, true, guide_close_cb);
    guide_btn_create(parent, "不再提示", GUIDE_BTN_GAP_HALF, false, guide_never_cb);

    /* 布局自检：正文超出可视区时才需要滚动；overflow=0 表示一屏放得下。
       （460×460 + 24px 字体下正常为 0；若换字体/改文案导致 >0，界面仍可用
       竖向滚动兜底，不会截断。） */
    lv_obj_update_layout(parent);
    ESP_LOGI(TAG, "first-boot guide shown (body overflow %d px, waiting for user)",
             (int)lv_obj_get_scroll_bottom(body));
}
