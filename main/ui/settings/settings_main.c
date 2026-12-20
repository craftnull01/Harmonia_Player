/**
 * @file settings_main.c
 * @brief 全屏设置菜单主文件（外壳 + 公共样式 + 页面拼装）
 *
 * 2026-11 重构：原 `ui/settings_menu.c`（1888 行）按页面拆成
 * 「主文件 + 每页一个片段」。主文件在这里用 `#include` 把片段按固定顺序
 * **拼进同一个编译单元**（unity build），因此：
 *   - static 状态句柄、static 函数、宏全部共享，执行效果与原单文件等价；
 *   - 片段文件（settings_nav.c / settings_page_*.c / settings_inner_confirm.c）
 *     **不要**加进 main/CMakeLists.txt，否则会被单独编译造成重复定义。
 *
 * 文件分工：
 *   settings_main.c           公共样式/行构建 + 外壳 + 聚合刷新 + show/hide
 *   settings_nav.c            懒加载入口表 / 返回 / 边缘点击 / header 返回按钮
 *   settings_page_root.c      根页面（功能入口列表）
 *   settings_page_sleep.c     睡眠定时器
 *   settings_page_display.c   显示设置 + 屏幕超时 + 歌词显示屏幕超时 + 屏幕旋转 + 触屏校准
 *   settings_page_audio.c     音频输出（耳机增益 0.5V/1.0V/2.0V / 解除音量限制）
 *   settings_page_playback.c  播放设置（记住播放位置 / 进度条模式）
 *   settings_page_clickwheel.c 虚拟 ClickWheel
 *   settings_page_time_date.c 时间与日期
 *   settings_page_power.c     电源选项
 *   settings_page_help.c      按键帮助
 *   settings_page_about.c     关于 + 开发者选项
 *   settings_page_license.c   第三方组件弹窗（关于页入口）
 *   settings_page_rescan.c    重新扫描 + 确认页
 *   settings_inner_confirm.c  「进入飞地」确认弹窗 + 「正在进入安全飞地」加载帧
 */

#include "ui/settings/settings_menu.h"

#include "core/fonts/font_icons.h"      /* ICON_*：assets/icons 烘进 NPF 的 PUA 图标字形 */
#include "core/fonts/system_font.h"
#include "core/hardware/audio/audio.h"
#include "core/hardware/audio/cs43131.h"   /* DAC 滤波档位（音频输出页子菜单） */
#include "core/hardware/audio/mp3_player.h"
#include "core/hardware/battery.h"
#include "core/hardware/bt/bt_service.h"
#include "core/hardware/display.h"
#include "core/hardware/rtc.h"
#include "core/player/player_controller.h"
#include "core/storage/bt_store.h"
#include "core/storage/config_store.h"
#include "core/storage/playlist.h"
#include "core/storage/playlist_store.h"
#include "core/system/fw_switch.h"
#include "core/ui/click_wheel.h"
#include "core/ui/global_style.h"
#include "core/ui/lvgl_port.h"
#include "core/utils/sleep_timer.h"
#include "core/utils/task_psram.h"
#include "ui/bt_settings.h"
#include "ui/confirm_dialog.h"
#include "ui/list_common.h"
#include "ui/main_ui.h"
#include "ui/now_playing.h"
#include "ui/time_date_popup.h"
#include "ui/toast.h"

#include <stdio.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

static const char *TAG = "settings_menu";

/* ------------------------------------------------------------------ */
/* 菜单尺寸与配色（暗色主题）                                            */
/* ------------------------------------------------------------------ */

/* 菜单四周留白边距（px）：菜单面板不贴屏幕边缘，四周露出背景层纯黑
   （盖住状态栏），点击边缘区域 = 返回上一级/关闭菜单。
   左右边距比上下大 23px（14+23=37）：侧边留给"外侧点击返回"的手势区
   更宽裕，上下保持 14 的紧凑留白。 */
#define MENU_MARGIN_VER  14   /* 上下边距 */
#define MENU_MARGIN_HOR  37   /* 左右边距 = 14 + 23 */

/* 菜单面板尺寸 = 全屏减去对应边距 */
#define MENU_W        (EXAMPLE_LCD_H_RES - MENU_MARGIN_HOR * 2)
#define MENU_H        (EXAMPLE_LCD_V_RES - MENU_MARGIN_VER * 2)

/* 暗色主题配色 */
#define MENU_BG_COLOR     lv_color_hex(0x000000)   /* 菜单/页面背景：纯黑 */
#define CARD_BG_COLOR     lv_color_hex(0x1E1E1E)   /* 行卡片：深灰（同播放页底色） */
#define CARD_PRESS_COLOR  lv_color_hex(0xFFC000)   /* 按下高亮：黄（与通知栏/设置页一致） */
#define TEXT_COLOR        lv_color_white()          /* 主文字：白 */
#define TEXT_DIM_COLOR    lv_palette_main(LV_PALETTE_GREY) /* 次要文字：灰 */
#define TEXT_HL_COLOR     lv_palette_main(LV_PALETTE_YELLOW) /* 选中项：黄 */

/* 行卡片内边距与间距 */
#define CARD_PAD_HOR  16
#define CARD_PAD_VER  14
#define CARD_GAP      12      /* 卡片间距（页面 flex 的 pad_row） */
#define PAGE_PAD      12      /* 页面四周留白 */
/* 行内图标字体：用 NPF 全字库（UI_SYSTEM_FONT）。
   - 自绘图标（font_icons.h 的 ICON_*，assets/icons 里的 PNG 烘成的 PUA 字形）只在 NPF 里；
   - LV_SYMBOL_* 是 montserrat 的 PUA 字形，NPF 没有，但 font_npf 的 fallback 链
     （NPF → montserrat_24）会接住，所以两种图标可以混用在同一张列表里。
   ⚠ 换成 UI_SYSTEM_FONT 后行高按 32 算（montserrat_24 是 29），卡片高度由标题文字决定，不受影响。 */
#define ICON_FONT     (UI_SYSTEM_FONT)

/* ------------------------------------------------------------------ */
/* 共享状态句柄                                                         */
/* ------------------------------------------------------------------ */

static lv_obj_t *s_menu            = NULL;  /* lv_menu 面板本体 */
static lv_obj_t *s_menu_bg         = NULL;  /* 全屏黑色背景层（盖住状态栏，接收边缘点击） */
static lv_obj_t *s_root_page       = NULL;  /* 根页面 */
static bool      s_visible         = false; /* 菜单当前是否显示 */

/* 背景层按下位置：CLICKED 时手指已抬起，需在 PRESSED 记录坐标用于判断
   "点击是否落在面板边缘"（面板内空白/控件点击会冒泡到背景层，需排除） */
static lv_point_t s_bg_press_point = { 0, 0 };

/* ------------------------------------------------------------------ */
/* 暗色主题应用                                                         */
/* ------------------------------------------------------------------ */

/* 行卡片：深灰圆角底，按下黄色高亮（点击行时视觉反馈） */
static void card_style_apply(lv_obj_t *card)
{
    lv_obj_set_style_bg_color(card, CARD_BG_COLOR, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 12, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_pad_left(card, CARD_PAD_HOR, 0);
    lv_obj_set_style_pad_right(card, CARD_PAD_HOR, 0);
    lv_obj_set_style_pad_top(card, CARD_PAD_VER, 0);
    lv_obj_set_style_pad_bottom(card, CARD_PAD_VER, 0);
    lv_obj_set_style_bg_color(card, CARD_PRESS_COLOR, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_set_scrollbar_mode(card, LV_SCROLLBAR_MODE_OFF);
}

/* 页面通用样式：黑底 + 四周留白 + 卡片间距 */
static void page_style_apply(lv_obj_t *page)
{
    lv_obj_set_style_bg_color(page, MENU_BG_COLOR, 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(page, PAGE_PAD, 0);
    lv_obj_set_style_pad_row(page, CARD_GAP, 0);
    lv_obj_set_style_border_width(page, 0, 0);
    /* 滚动条：深灰（暗色主题） */
    lv_obj_set_style_bg_color(page, lv_color_hex(0x333333), LV_PART_SCROLLBAR);
}

/* 设置 header 里的返回按钮与标题文字为暗色风格：
   lv_menu 内部创建（back_btn + title label），遍历子对象统一处理，
   避免依赖内部结构（按类型识别 label / btn）。 */
static void header_style_apply(lv_obj_t *menu)
{
    lv_obj_t *header = lv_menu_get_main_header(menu);
    if (header == NULL) {
        return;
    }
    lv_obj_set_style_bg_color(header, MENU_BG_COLOR, 0);
    lv_obj_set_style_bg_opa(header, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(header, 0, 0);

    /* 遍历 header 子对象：返回按钮透明化 + 白色图标；标题文字白色+系统字体 */
    uint32_t cnt = lv_obj_get_child_cnt(header);
    for (uint32_t i = 0; i < cnt; i++) {
        lv_obj_t *child = lv_obj_get_child(header, i);
        if (lv_obj_check_type(child, &lv_button_class)) {   /* v9: lv_btn_class → lv_button_class */
            lv_obj_set_style_bg_opa(child, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(child, 0, 0);
            lv_obj_set_style_pad_all(child, 8, 0);
            /* 按钮内图标（lv_img 渲染的符号）染白 */
            uint32_t icnt = lv_obj_get_child_cnt(child);
            for (uint32_t j = 0; j < icnt; j++) {
                lv_obj_t *icon = lv_obj_get_child(child, j);
                if (lv_obj_check_type(icon, &lv_image_class)) {   /* v9: lv_img_class → lv_image_class */
                    lv_obj_set_style_image_recolor(icon, TEXT_COLOR, 0);
                    lv_obj_set_style_image_recolor_opa(icon, LV_OPA_COVER, 0);
                }
            }
        } else if (lv_obj_check_type(child, &lv_label_class)) {
            /* header 标题（当前页面名，中文） */
            lv_obj_set_style_text_font(child, UI_SYSTEM_FONT, 0);
            lv_obj_set_style_text_color(child, TEXT_COLOR, 0);
        }
    }
}

/* ------------------------------------------------------------------ */
/* 行构建辅助                                                           */
/* ------------------------------------------------------------------ */

/* 创建一行卡片（lv_menu cont）：图标 + 标题 + 可选右侧状态文字。
   返回行句柄；status_out 非 NULL 时返回状态 label 句柄（供刷新）。
   行默认可点击（调用方决定挂跳页事件还是点击事件）。 */
static lv_obj_t *menu_row_create(lv_obj_t *page, const char *icon,
                                 const char *title, lv_obj_t **status_out)
{
    lv_obj_t *row = lv_menu_cont_create(page);
    card_style_apply(row);

    if (icon != NULL) {
        lv_obj_t *icon_lbl = lv_label_create(row);
        lv_label_set_text(icon_lbl, icon);
        lv_obj_set_style_text_font(icon_lbl, ICON_FONT, 0);
        lv_obj_set_style_text_color(icon_lbl, TEXT_DIM_COLOR, 0);
    }

    lv_obj_t *title_lbl = lv_label_create(row);
    lv_label_set_text(title_lbl, title);
    lv_obj_set_style_text_font(title_lbl, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(title_lbl, TEXT_COLOR, 0);
    lv_obj_set_flex_grow(title_lbl, 1);          /* 标题占满剩余宽度 */

    if (status_out != NULL) {
        *status_out = lv_label_create(row);
        lv_label_set_text(*status_out, "");
        lv_obj_set_style_text_font(*status_out, UI_SYSTEM_FONT, 0);
        lv_obj_set_style_text_color(*status_out, TEXT_DIM_COLOR, 0);
    }
    return row;
}

/* 简单文本行（无图标，静态文本）：帮助/关于页用 */
static lv_obj_t *menu_text_row_create(lv_obj_t *page, const char *text)
{
    lv_obj_t *row = lv_menu_cont_create(page);
    card_style_apply(row);

    lv_obj_t *lbl = lv_label_create(row);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(lbl, TEXT_COLOR, 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);  /* 超宽自动换行 */
    lv_obj_set_flex_grow(lbl, 1);                      /* 占满行宽，换行生效 */
    return row;
}

/* 灰色小字说明行（无图标，静态文本）：设置项下方的补充说明用。
   卡片样式与普通行一致，仅文字灰色，视觉上弱化区分。 */
static lv_obj_t *menu_note_row_create(lv_obj_t *page, const char *text)
{
    lv_obj_t *row = lv_menu_cont_create(page);
    card_style_apply(row);

    lv_obj_t *lbl = lv_label_create(row);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_font(lbl, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(lbl, TEXT_DIM_COLOR, 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_flex_grow(lbl, 1);
    return row;
}

/* ------------------------------------------------------------------ */
/* 片段之间的前向声明（片段按固定顺序拼在下面）                          */
/* ------------------------------------------------------------------ */

/* 各子页构建器（**幂等**：已构建则直接返回句柄），定义在对应片段里。
   根页面与父页面会引用，故先统一声明。 */
static lv_obj_t *sleep_page_build(void);
static lv_obj_t *display_page_build(void);
static lv_obj_t *screen_off_page_build(void);
static lv_obj_t *lyrics_timeout_page_build(void);
static lv_obj_t *rotation_page_build(void);
static lv_obj_t *hand_page_build(void);
static lv_obj_t *audio_page_build(void);
static lv_obj_t *playback_page_build(void);
static lv_obj_t *seek_mode_page_build(void);
static lv_obj_t *cw_page_build(void);
static lv_obj_t *time_date_page_build(void);
static lv_obj_t *power_page_build(void);
static lv_obj_t *help_page_build(void);
static lv_obj_t *about_page_build(void);
static lv_obj_t *dev_page_build(void);
static lv_obj_t *rescan_page_build(void);
static lv_obj_t *rescan_confirm_page_build(void);

/* 跨片段共享的函数 */
static void menu_refresh_root(void);                  /* 定义在本文件末尾（聚合刷新） */
static void license_dialog_show(void);                /* settings_page_license.c */
static void rescan_count_refresh_once(void);          /* settings_page_root.c */
static void audio_settings_refresh(void);             /* settings_page_audio.c */
static void playback_settings_refresh(void);          /* settings_page_playback.c */

/* ------------------------------------------------------------------ */
/* 页面片段（unity build：拼进本编译单元，勿单独编译）                    */
/* ------------------------------------------------------------------ */

#include "settings_nav.c"
#include "settings_page_root.c"
#include "settings_page_sleep.c"
#include "settings_page_display.c"
#include "settings_page_audio.c"
#include "settings_page_playback.c"
#include "settings_page_clickwheel.c"
#include "settings_page_time_date.c"
#include "settings_inner_confirm.c"
#include "settings_page_power.c"
#include "settings_page_help.c"
#include "settings_page_license.c"
#include "settings_page_about.c"
#include "settings_page_rescan.c"

/* ------------------------------------------------------------------ */
/* 根页面聚合刷新                                                       */
/* ------------------------------------------------------------------ */

/* 刷新根页面各行的状态文字（打开菜单/开关切换后调用）。
   ⚠ 本函数在所有片段之后定义：它要访问各片段里的状态 label 句柄，
   unity build 下这些 static 变量在本编译单元内可见。 */
static void menu_refresh_root(void)
{
    if (s_sleep_auto_status != NULL) {
        uint8_t mode = (uint8_t)config_store_get_sleep_auto_mode();
        if (mode >= CONFIG_STORE_SLEEP_AUTO_COUNT) {
            mode = CONFIG_STORE_SLEEP_AUTO_OFF;
        }
        lv_label_set_text(s_sleep_auto_status, SLEEP_AUTO_TXT[mode]);
    }
    if (s_sleep_range_status != NULL) {
        char buf[24];
        sleep_range_format(buf, sizeof(buf));
        lv_label_set_text(s_sleep_range_status, buf);
    }
    if (s_awake_status != NULL) {
        lv_label_set_text(s_awake_status,
                          config_store_get_sleep_awake() ? "开" : "关");
    }
    /* 「重新扫描」子页：自动重扫开/关 */
    if (s_auto_rescan_status != NULL) {
        lv_label_set_text(s_auto_rescan_status,
                          config_store_get_auto_rescan() ? "开" : "关");
    }
    if (s_screen_off_status != NULL) {
        char buf[16];
        screen_off_format(config_store_get_screen_off_s(), buf, sizeof(buf));
        lv_label_set_text(s_screen_off_status, buf);
    }
    if (s_lyrics_timeout_status != NULL) {
        char buf[16];
        screen_off_format(config_store_get_lyrics_timeout_s(), buf, sizeof(buf));
        lv_label_set_text(s_lyrics_timeout_status, buf);
    }
    /* 虚拟 ClickWheel 子页三行（开关 / 方向 / 速度） */
    if (s_cw_enable_status != NULL) {
        lv_label_set_text(s_cw_enable_status,
                          config_store_get_click_wheel() ? "开" : "关");
    }
    if (s_cw_dir_status != NULL) {
        lv_label_set_text(s_cw_dir_status,
                          config_store_get_click_wheel_reverse() ? "反转" : "正常");
    }
    if (s_cw_speed_status != NULL) {
        lv_label_set_text(s_cw_speed_status,
                          CW_SPEED_TXT[config_store_get_click_wheel_speed()]);
    }
    /* 蓝牙：关 / 开 / 已连接设备名 */
    if (s_bt_status != NULL) {
        if (!bt_service_is_enabled()) {
            lv_label_set_text(s_bt_status, "关");
        } else if (bt_service_is_connected()) {
            lv_label_set_text(s_bt_status, bt_service_connected_name());
        } else {
            lv_label_set_text(s_bt_status, "开");
        }
    }
    /* 「播放设置」页：记住播放位置开/关 / 进度条模式 */
    /* 「音频输出」页：耳机增益当前电压 / 解除音量限制开/关 */
    audio_settings_refresh();
    /* 「播放设置」页：记住播放位置开/关 / 进度条模式 */
    playback_settings_refresh();
    menu_refresh_time_date();
}

/* ------------------------------------------------------------------ */
/* 页面构建（子页懒加载）                                                */
/* ------------------------------------------------------------------ */

/* ⚠ 整个设置菜单常驻**实测约 29KB 内部 RAM（= DMA 池）、构建耗时约 310ms**
   （`IRAM_DMA_AUDIT.md` 早期按残差估的"约 55KB"偏大，2026-09 实测修正为
   29KB：`ui:after app_ui_create` 的内部 RAM 从 27.6KB 余量变回 56.4KB）。
   为把它从**开机路径**上彻底移除，页面改为**分级懒加载**：
     - 外壳（背景层 + lv_menu + header）与根页面：首次打开菜单时构建
       （实测 44ms）；
     - 各子页（含开发者选项、显示设置里的四个子页）：**首次点进该子页时**才构建。
   实测效果：开机主界面提前约 305ms 出现（1943 → 1638ms），且未打开过设置时
   常驻内部 RAM / DMA 各多出约 29KB（SD 读余量同步变宽松）。 */

/* ------------------------------------------------------------------ */
/* 对外接口                                                             */
/* ------------------------------------------------------------------ */

/* 构建菜单外壳（背景层 + lv_menu + header + 根页面），**仅**由首次
   settings_menu_show() 调用（懒加载，见文件头与 settings_menu_show 注释）。
   各子页不在这里构建，由 lazy_row_create 的行在首次点进时构建。 */
static void settings_menu_shell_create(void)
{
    if (s_menu != NULL) {
        return;
    }

    /* 全屏黑色背景层：盖住顶层状态栏（边缘露出的区域显示纯黑），
       同时接收"面板外"的点击（边缘点击 = 返回上一级/关闭菜单）。
       ⚠ 本层必须比状态栏/通知栏**晚**创建才能盖住它们：现在改为首次打开
       菜单时创建，天然晚于它们（也晚于 ClickWheel），层级关系不变 */
    s_menu_bg = lv_obj_create(lv_scr_act());
    lv_obj_set_size(s_menu_bg, EXAMPLE_LCD_H_RES, EXAMPLE_LCD_V_RES);
    lv_obj_set_pos(s_menu_bg, 0, 0);
    lv_obj_set_style_bg_color(s_menu_bg, MENU_BG_COLOR, 0);
    lv_obj_set_style_bg_opa(s_menu_bg, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_menu_bg, 0, 0);
    lv_obj_set_style_radius(s_menu_bg, 0, 0);
    lv_obj_set_style_pad_all(s_menu_bg, 0, 0);
    lv_obj_clear_flag(s_menu_bg, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(s_menu_bg, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(s_menu_bg, menu_bg_pressed_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_menu_bg, menu_bg_click_cb, LV_EVENT_CLICKED, NULL);

    /* lv_menu 面板：全屏背景层的子对象（相对它偏移左右/上下边距），
       四周留边距，圆角 + 深灰细边框勾勒面板，方便点击面板边缘的返回按钮。
       默认隐藏，由 show 显示 */
    s_menu = lv_menu_create(s_menu_bg);
    lv_obj_set_size(s_menu, MENU_W, MENU_H);
    lv_obj_set_pos(s_menu, MENU_MARGIN_HOR, MENU_MARGIN_VER);
    lv_obj_set_style_bg_color(s_menu, MENU_BG_COLOR, 0);
    lv_obj_set_style_bg_opa(s_menu, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_menu, 24, 0);          /* 面板圆角 */
    lv_obj_set_style_border_width(s_menu, 1, 0);     /* 深灰细边框 */
    lv_obj_set_style_border_color(s_menu, lv_color_hex(0x333333), 0);
    lv_obj_set_style_border_opa(s_menu, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(s_menu, 0, 0);
    lv_obj_set_scrollbar_mode(s_menu, LV_SCROLLBAR_MODE_OFF);

    /* 根页面也显示返回按钮（= 关闭菜单），子页面返回按钮 = 返回上级
       （v9 改名：lv_menu_set_mode_root_back_btn → ..._button，枚举也由
        LV_MENU_ROOT_BACK_BTN_* 改为 LV_MENU_ROOT_BACK_BUTTON_*） */
    lv_menu_set_mode_root_back_button(s_menu, LV_MENU_ROOT_BACK_BUTTON_ENABLED);

    /* 构建页面 */
    root_page_build();

    /* header 暗色化（返回按钮 + 标题） */
    header_style_apply(s_menu);

    /* 根页面返回按钮：点击 = 关闭菜单（v9: ..._back_btn → ..._back_button） */
    lv_obj_t *back = lv_menu_get_main_header_back_button(s_menu);
    lv_obj_add_event_cb(back, back_btn_cb, LV_EVENT_CLICKED, NULL);

    /* 初始显示根页面 */
    lv_menu_set_page(s_menu, s_root_page);
    lv_obj_add_flag(s_menu, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_menu_bg, LV_OBJ_FLAG_HIDDEN);
    s_visible = false;

    ESP_LOGI(TAG, "settings menu shell created (lv_menu, dark theme, "
                  "margin h=%d v=%d)", MENU_MARGIN_HOR, MENU_MARGIN_VER);
}

void settings_menu_show(void)
{
    /* 懒加载：整个菜单不再开机常驻（见文件头"页面构建"注释）。首次打开时
       在这里建"外壳 + 根页面"（实测 44ms），各子页在首次点进时才建——开机
       因此省下约 29KB 内部 RAM（= DMA 池）与约 305ms 的主界面等待。 */
    if (s_menu == NULL) {
        int64_t t0 = esp_timer_get_time();
        settings_menu_shell_create();
        ESP_LOGI(TAG, "settings menu created on first open (%d ms)",
                 (int)((esp_timer_get_time() - t0) / 1000));
    }
    if (s_menu == NULL) {
        return;   /* 创建失败（理论上不会；LVGL 分配失败会直接 assert） */
    }
    /* 隐藏主界面（lv_tabview）：底层页面（尤其播放页 460x460 封面大图）
       不再参与重绘，消除菜单滚动时被底层大图拖慢的卡顿。
       菜单本身是全屏独立覆盖层，隐藏主界面不影响其显示 */
    main_ui_set_visible(false);
    /* 隐藏 ClickWheel 按钮：它与本菜单同在屏幕层、但创建更早（见
       core/ui/click_wheel.h），菜单的 s_menu_bg 虽盖住它，按钮仍会拦截
       该区域的触摸，故显式隐藏 */
    click_wheel_set_overlay(true);

    /* 重置到根页面：仅当当前不在根页面时才清历史并切回。
       ⚠ 不能无条件 clear_history + set_page(root)：main_page 已是 root 时
       lv_menu_set_page 会因"相同页面"guard 直接返回，历史被清成 0，
       导致从根进入子页时 cur_depth=1、返回按钮被误判为根（点击变成
       关闭菜单而非返回）。保持在根时不动，cur_depth 维持 >=1。 */
    if (lv_menu_get_cur_main_page(s_menu) != s_root_page) {
        lv_menu_clear_history(s_menu);
        lv_menu_set_page(s_menu, s_root_page);
    }
    menu_refresh_root();
    /* 重新扫描行的歌曲总数：整个会话只在首次显示菜单时统计一次
       （见 rescan_count_refresh_once 注释） */
    rescan_count_refresh_once();

    lv_obj_clear_flag(s_menu_bg, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_menu, LV_OBJ_FLAG_HIDDEN);
    s_visible = true;
    /* 恢复耳机状态轮询（隐藏期间暂停，见 settings_page_playback.c） */
    playback_status_timer_set_active(true);
    ESP_LOGI(TAG, "settings menu shown");
}

void settings_menu_hide(void)
{
    if (s_menu == NULL) {
        return;
    }
    lv_obj_add_flag(s_menu, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_menu_bg, LV_OBJ_FLAG_HIDDEN);
    s_visible = false;
    /* 暂停耳机状态轮询：菜单隐藏时不必每秒空转（页面/定时器都不销毁） */
    playback_status_timer_set_active(false);
    /* 恢复主界面显示（页面状态/滚动位置全部保留）+ 恢复顶层 ClickWheel */
    main_ui_set_visible(true);
    click_wheel_set_overlay(false);
    ESP_LOGI(TAG, "settings menu hidden");
}

bool settings_menu_is_visible(void)
{
    return s_visible;
}
