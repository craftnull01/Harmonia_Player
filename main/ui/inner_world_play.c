#include "ui/inner_world_play.h"

#include <stdio.h>
#include <string.h>

#include "core/fonts/system_font.h"
#include "core/hardware/display.h"
#include "core/image/default_cover.h"
#include "core/system/usb_uac.h"
#include "core/ui/global_style.h"
#include "ui/list_common.h"

#include "esp_log.h"
#include "lvgl.h"

static const char *TAG = "iw_play";

/* ------------------------------------------------------------------ */
/* 布局：**逐项对齐播放器的正在播放页**（ui/now_playing.c 的 NP_* 常量）  */
/* ------------------------------------------------------------------ */

/* 标题栏 / 控制栏高度（与播放页完全相同） */
#define IWP_TITLE_BAR_H    99
#define IWP_CONTROL_BAR_H  144

/* 标题栏/控制栏半透明黑（75%≈191/255，与播放页同款） */
#define IWP_BARS_OPA       ((lv_opa_t)191)

/* 页面底色：深灰（封面未铺满处露出，与播放页一致） */
#define IWP_PAGE_BG_COLOR  0x1e1e1e

/* 控制按钮（与播放页同款：81×81、间距 8、图标 28px、播放键 32px） */
#define IWP_BTN_W          81
#define IWP_BTN_H          81
#define IWP_BTN_GAP        8

/* 第一行（时长 + 三个按钮）中心相对控制栏中心的 y 偏移（控制栏 144 → 中心 72，
   按钮行中心 48 → 偏移 -24，与播放页 NP_ROW1_OFFSET 相同） */
#define IWP_ROW1_OFFSET    (-24)

/* 时长文字左右边距（与播放页 NP_SIDE_PAD 相同） */
#define IWP_SIDE_PAD       20

/* 进度条：**只隐藏，位置保留**（用户 2026-11 要求）。
   与播放页的 6px 细条 / y=109 完全一致；DAC 模式没有"播放位置"可拖动，
   所以不接任何事件，也不创建那层覆盖到屏幕底部的透明触控层。 */
#define IWP_SLIDER_Y       109
#define IWP_SLIDER_H       6

/* 控制按钮图标字体（与播放页相同：28px；播放键 32px 突出） */
#define IWP_ICON_FONT      (&lv_font_montserrat_28)
#define IWP_PLAY_ICON_FONT (&lv_font_montserrat_32)

/* 未进入模式时的占位文案 */
#define IWP_IDLE_TITLE     "还没有选择模式"
#define IWP_IDLE_SUB       "在上一个页面选择「USB声卡」"

/* ------------------------------------------------------------------ */
/* 状态                                                                */
/* ------------------------------------------------------------------ */

static lv_obj_t *s_page       = NULL;   /* 第 2 页容器 */
static lv_obj_t *s_title      = NULL;   /* 歌曲名 / 模式名（跑马灯） */
static lv_obj_t *s_sub        = NULL;   /* 艺术家 + 状态 / 说明（跑马灯） */
static lv_obj_t *s_play_icon  = NULL;   /* 播放/暂停按钮图标 */
static lv_obj_t *s_prev_btn   = NULL;
static lv_obj_t *s_play_btn   = NULL;
static lv_obj_t *s_next_btn   = NULL;

static iw_mode_t s_mode = IW_MODE_NONE;

/* ------------------------------------------------------------------ */
/* 小工具                                                              */
/* ------------------------------------------------------------------ */

/* 跑马灯 label：宽度撑满父容器内容区，超长自动滚动（节奏走全局配置） */
static lv_obj_t *play_marquee_create(lv_obj_t *parent, const char *text,
                                     lv_color_t color)
{
    lv_obj_t *lbl = lv_label_create(parent);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(lbl, color, 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_width(lbl, LV_PCT(100));
    global_style_marquee_attach(lbl);
    return lbl;
}

/* 控制按钮：与播放页 np_make_icon_btn 完全同款 —— 无背景无阴影，
   仅按下时 40% 灰反馈；图标默认白色。 */
static lv_obj_t *play_icon_btn_create(lv_obj_t *parent, const char *icon,
                                      lv_event_cb_t cb, lv_obj_t **out_lbl)
{
    lv_obj_t *btn = lv_btn_create(parent);
    lv_obj_remove_style_all(btn);          /* 去掉默认样式（阴影/背景/边框） */
    lv_obj_set_size(btn, IWP_BTN_W, IWP_BTN_H);
    lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_color(btn, lv_palette_main(LV_PALETTE_GREY),
                              LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_40, LV_STATE_PRESSED);
    if (cb != NULL) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    }

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, icon);
    lv_obj_set_style_text_font(lbl, IWP_ICON_FONT, 0);
    lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
    lv_obj_center(lbl);

    if (out_lbl != NULL) {
        *out_lbl = lbl;
    }
    return btn;
}

/* ------------------------------------------------------------------ */
/* 模式切换                                                            */
/* ------------------------------------------------------------------ */

/* 三个控制按钮的可用性：USB 声卡是电脑在放歌，本机只能调音量/EQ
   （音量在控制中心），按钮置灰。 */
static void play_set_controls_enabled(bool enabled)
{
    lv_obj_t *btns[] = { s_prev_btn, s_play_btn, s_next_btn };
    for (size_t i = 0; i < sizeof(btns) / sizeof(btns[0]); i++) {
        if (btns[i] == NULL) {
            continue;
        }
        lv_obj_set_style_opa(btns[i], enabled ? LV_OPA_COVER : LV_OPA_50, 0);
        if (enabled) {
            lv_obj_add_flag(btns[i], LV_OBJ_FLAG_CLICKABLE);
        } else {
            lv_obj_clear_flag(btns[i], LV_OBJ_FLAG_CLICKABLE);
        }
    }
}

void inner_world_play_set_mode(iw_mode_t mode)
{
    s_mode = mode;
    if (s_page == NULL) {
        return;
    }

    switch (mode) {
    case IW_MODE_UAC:
        global_style_marquee_set_text(s_title, "USB声卡");
        global_style_marquee_set_text(s_sub, "未连接");
        play_set_controls_enabled(false);
        break;
    default:
        global_style_marquee_set_text(s_title, IWP_IDLE_TITLE);
        global_style_marquee_set_text(s_sub, IWP_IDLE_SUB);
        play_set_controls_enabled(false);
        break;
    }
    inner_world_play_refresh();
}

/* ------------------------------------------------------------------ */
/* 周期刷新（500ms）                                                    */
/* ------------------------------------------------------------------ */

/* USB 声卡模式：主标题固定「USB声卡」，副标题只有三种（用户 2026-11 指定）：
   未连接（主机没挂载）/ 已连接（挂载了但没开流）/ 48000 24bit（正在播放的格式）。 */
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
    global_style_marquee_set_text(s_sub, sub);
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
    ui_page_style(page);
    /* 本页自己铺不透明底色：封面 460×460 铺满，但边界处要露出深灰 */
    lv_obj_set_style_bg_color(page, lv_color_hex(IWP_PAGE_BG_COLOR), 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    s_page = page;

    /* 全屏默认封面（与播放页同款素材，RGB565 快速路径；不可点） */
    lv_obj_t *cover = lv_img_create(page);
    lv_img_set_src(cover, default_cover_img());
    lv_image_set_inner_align(cover, LV_IMAGE_ALIGN_CENTER);
    lv_obj_set_size(cover, EXAMPLE_LCD_H_RES, EXAMPLE_LCD_V_RES);
    lv_obj_set_pos(cover, 0, 0);
    lv_obj_clear_flag(cover, LV_OBJ_FLAG_CLICKABLE);

    /* ---- 顶部标题栏（75% 半透明黑，位于状态栏下方）---- */
    lv_obj_t *title_bar = lv_obj_create(page);
    lv_obj_set_size(title_bar, EXAMPLE_LCD_H_RES, IWP_TITLE_BAR_H);
    lv_obj_set_pos(title_bar, 0, UI_STATUS_BAR_H);
    lv_obj_set_style_bg_color(title_bar, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(title_bar, IWP_BARS_OPA, 0);
    lv_obj_set_style_border_width(title_bar, 0, 0);
    lv_obj_set_style_radius(title_bar, 0, 0);
    lv_obj_set_style_pad_left(title_bar, IWP_SIDE_PAD, 0);
    lv_obj_set_style_pad_right(title_bar, IWP_SIDE_PAD, 0);
    lv_obj_set_style_pad_top(title_bar, 10, 0);
    lv_obj_set_style_pad_bottom(title_bar, 0, 0);
    lv_obj_clear_flag(title_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(title_bar, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(title_bar, LV_OBJ_FLAG_CLICKABLE);

    s_title = play_marquee_create(title_bar, "", lv_color_white());
    lv_obj_set_pos(s_title, 0, 0);
    s_sub = play_marquee_create(title_bar, "", lv_palette_main(LV_PALETTE_GREY));
    lv_obj_set_pos(s_sub, 0, 40);

    /* ---- 底部控制栏（75% 半透明黑，布局逐项对齐播放页）---- */
    lv_obj_t *bar = lv_obj_create(page);
    lv_obj_set_size(bar, EXAMPLE_LCD_H_RES, IWP_CONTROL_BAR_H);
    lv_obj_set_pos(bar, 0, EXAMPLE_LCD_V_RES - IWP_CONTROL_BAR_H);
    lv_obj_set_style_bg_color(bar, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(bar, IWP_BARS_OPA, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_radius(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_clear_flag(bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(bar, LV_SCROLLBAR_MODE_OFF);

    /* 左右时长：**一并隐藏**（用户 2026-11 要求）。
       DAC 模式没有"播放位置/总时长"（AVRCP 不上报时长），显示 0:00 反而误导；
       三个按钮是按控制栏中心对齐的（不依赖这两个 label），去掉它们按钮位置不变。 */

    /* 三个控制按钮：居中排列，间距与播放页一致（中心距 89 = 81 + 8） */
    s_prev_btn = play_icon_btn_create(bar, LV_SYMBOL_PREV, NULL, NULL);
    lv_obj_align(s_prev_btn, LV_ALIGN_CENTER, -(IWP_BTN_W + IWP_BTN_GAP),
                 IWP_ROW1_OFFSET);

    s_play_btn = play_icon_btn_create(bar, LV_SYMBOL_PLAY, NULL, &s_play_icon);
    lv_obj_align(s_play_btn, LV_ALIGN_CENTER, 0, IWP_ROW1_OFFSET);
    /* 播放键图标大一号（与播放页相同） */
    lv_obj_set_style_text_font(s_play_icon, IWP_PLAY_ICON_FONT, 0);

    s_next_btn = play_icon_btn_create(bar, LV_SYMBOL_NEXT, NULL, NULL);
    lv_obj_align(s_next_btn, LV_ALIGN_CENTER, IWP_BTN_W + IWP_BTN_GAP,
                 IWP_ROW1_OFFSET);

    /* 进度条：创建出来占住播放页的位置，但**隐藏且不可交互**
       （用户 2026-11 要求"只隐藏，保留位置"）。 */
    lv_obj_t *slider = lv_slider_create(bar);
    lv_obj_set_size(slider, EXAMPLE_LCD_H_RES - 2 * IWP_SIDE_PAD, IWP_SLIDER_H);
    lv_obj_set_pos(slider, IWP_SIDE_PAD, IWP_SLIDER_Y);
    lv_slider_set_range(slider, 0, 1);
    lv_slider_set_value(slider, 0, LV_ANIM_OFF);
    lv_obj_clear_flag(slider, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(slider, LV_OBJ_FLAG_HIDDEN);

    /* 初始状态：未选择模式（三个控制按钮置灰） */
    inner_world_play_set_mode(IW_MODE_NONE);

    ESP_LOGI(TAG, "play page created (player-like bars, slider hidden)");
    return page;
}
