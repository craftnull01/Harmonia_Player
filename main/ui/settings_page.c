#include "ui/settings_page.h"

#include "sdkconfig.h"

#include "core/fonts/font_icons.h"      /* ICON_*：assets/icons 烘进 NPF 的 PUA 图标字形 */
#include "core/fonts/system_font.h"
#include "core/hardware/audio/sound_preset.h"   /* 内置音效方案（QYOS 移植） */
#include "core/hardware/display.h"
#include "core/music/lyrics.h"
#include "core/player/player_controller.h"
#include "core/storage/config_store.h"
#include "core/utils/sleep_timer.h"
#include "ui/grid_common.h"
#include "ui/list_common.h"
#include "ui/player_ticker.h"
#include "ui/settings/settings_menu.h"   /* 「更多功能」说明弹窗（复用里世界确认流程） */
#include "ui/sound_preset_popup.h"      /* 「音效方案」弹窗（QYOS 移植） */
#include "ui/toast.h"
#include "ui/watchface.h"               /* 时钟表盘（锁屏）：第 6 格点击立即显示 */

#include <stdio.h>

#include "esp_log.h"
#include "lvgl.h"

static const char *TAG = "settings_page";

/* ------------------------------------------------------------------ */
/* 九宫格布局参数（几何与「更多功能」页共用，见 ui/grid_common.h）        */
/* ------------------------------------------------------------------ */

/* 设置页整体放在一张深灰圆角卡片上（周围黑色留边）：左右/下边距 15px
   （列表页同款留白）、上边距 6px（用户查看后定终值）。
   ⚠ 卡片/网格/格子/图标的尺寸全部来自 ui/grid_common.h 的 UI_GRID_* 宏：
   2026-11 前这里与更多功能页各抄了一份常量，改一处必漏另一处。 */

/* 睡眠定时档位（分钟），点击在档位间轮换 */
static const uint32_t SLEEP_STEPS[] = { 15, 30, 45, 60, 90, 120, 180, 240 };
#define SLEEP_STEP_COUNT  (sizeof(SLEEP_STEPS) / sizeof(SLEEP_STEPS[0]))

/* 睡眠剩余时间刷新周期（ms）：剩余时间显示"分:秒"，需每秒更新 */
#define SLEEP_REFRESH_MS  1000

/* 功能格子的图标/文字句柄（供交互与定时刷新更新） */
static lv_obj_t *s_loop_icon     = NULL;   /* 播放模式图标（随模式切换） */
static lv_obj_t *s_loop_status   = NULL;   /* 播放模式文字（当前循环方式） */
static lv_obj_t *s_shuffle_icon  = NULL;   /* 顺序/随机图标 */
static lv_obj_t *s_shuffle_status = NULL;  /* 顺序播放/随机播放 */
static lv_obj_t *s_sleep_status  = NULL;   /* 睡眠定时：OFF / 剩余 MM:SS */
#if CONFIG_LYRICS
static lv_obj_t *s_lyrics_status = NULL;   /* 歌词开关：歌词关闭/歌词开启/无歌词/无效歌词 */
static lv_obj_t *s_sound_status  = NULL;   /* 音效方案：原声直出/润泽人声/古典交响/未选 */
static int       s_lyrics_shown  = -1;     /* 上次显示的歌词状态码（避免每 tick 重设） */
#endif

/* 上次显示的剩余秒数：文本未变时跳过刷新，避免每秒无谓重绘 */
static uint32_t s_sleep_last_s = 0;

/* 本次按压是否已发生过长按：LVGL 8.4 中长按后松开仍会发送 CLICKED
   （long_pr_sent 只抑制 SHORT_CLICKED），用该标志忽略长按后的点击，
   避免"长按切 Off 后松手又被点击逻辑切回档位"。 */
static bool s_sleep_long_pressed = false;

/* ------------------------------------------------------------------ */
/* 状态文字刷新                                                         */
/* ------------------------------------------------------------------ */

/* 播放模式：图标与文字随循环方式切换（"文字压缩到一行"）。
   ⚠ 数据源用 config_store 而不是 player_controller_get_loop_mode()：循环模式
   由控制器任务**异步**应用，配置变更回调派发时控制器可能还没处理到；config_store
   的活跃配置值已经更新，是这里的稳定来源（两者平时总是一致的：
   player_controller_set_loop_mode 会同时写两处）。 */
static void settings_refresh_loop(void)
{
    if (s_loop_icon == NULL || s_loop_status == NULL) {
        return;
    }
    switch (config_store_get_loop_mode()) {
    case PLAYER_LOOP_ALL:
        lv_label_set_text(s_loop_icon, LV_SYMBOL_LOOP);
        lv_label_set_text(s_loop_status, "全部循环");
        break;
    case PLAYER_LOOP_SINGLE:
        lv_label_set_text(s_loop_icon, LV_SYMBOL_LOOP "1");
        lv_label_set_text(s_loop_status, "单曲循环");
        break;
    default: /* PLAYER_LOOP_LIST */
        lv_label_set_text(s_loop_icon, LV_SYMBOL_LIST);
        lv_label_set_text(s_loop_status, "列表循环");
        break;
    }
}

/* 顺序/随机播放：图标与文字随开关切换。
   顺序播放用 "AZ" 文字当图标（睡眠定时器 2026-11 起改用自绘图标 ICON_SLEEP_TIMER），随机播放用
   LV_SYMBOL_SHUFFLE 图标。 */
static void settings_refresh_shuffle(void)
{
    if (s_shuffle_icon == NULL || s_shuffle_status == NULL) {
        return;
    }
    if (config_store_get_shuffle()) {
        lv_label_set_text(s_shuffle_icon, LV_SYMBOL_SHUFFLE);
        lv_label_set_text(s_shuffle_status, "随机播放");
    } else {
        lv_label_set_text(s_shuffle_icon, "AZ");
        lv_label_set_text(s_shuffle_status, "顺序播放");
    }
}

/* 睡眠定时：未定时显示 OFF；定时中显示剩余时间"分:秒"（每秒刷新） */
static void settings_refresh_sleep(void)
{
    if (s_sleep_status == NULL) {
        return;
    }
    uint32_t remain = sleep_timer_get_remaining_s();
    if (remain == 0) {
        lv_label_set_text(s_sleep_status, "OFF");
        s_sleep_last_s = 0;
        return;
    }
    if (remain != s_sleep_last_s) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%u:%02u", remain / 60, remain % 60);
        lv_label_set_text(s_sleep_status, buf);
        s_sleep_last_s = remain;
    }
}

/* 歌词开关（第 5 格）状态文字：
   - 开关关闭 → "歌词关闭"（不关心当前是否加载了歌词）
   - 开关开启 + 有可用歌词 → "歌词开启"
   - 开关开启 + 没有 .lrc → "无歌词"
   - 开关开启 + 文件无效/无时间标签 → "无效歌词"
   状态码 = 开关位(0x10) | lyrics_state；只在变化时改 label，避免 500ms
   一次的播放状态轮询反复重绘。 */
static void settings_refresh_lyrics(void)
{
#if CONFIG_LYRICS
    if (s_lyrics_status == NULL) {
        return;
    }
    bool on = config_store_get_lyrics();
    lyrics_state_t st = on ? lyrics_get_state() : LYRICS_STATE_NONE;
    int key = (on ? 0x10 : 0x00) | (int)st;
    if (key == s_lyrics_shown) {
        return;
    }
    s_lyrics_shown = key;

    const char *text;
    if (!on) {
        text = "歌词关闭";
    } else if (st == LYRICS_STATE_OK) {
        text = "歌词开启";
    } else if (st == LYRICS_STATE_INVALID) {
        text = "无效歌词";
    } else {
        text = "无歌词";   /* NO_FILE / NONE（尚未加载） */
    }
    lv_label_set_text(s_lyrics_status, text);
#endif
}

/* 音效方案格子状态文字（QYOS「音效方案」移植）：
   选了内置方案显示方案名；没选（0xFF）时显示"未选"——此时 EQ 由蓝牙设置页 /
   更多功能页的 .eq 入口决定，与本格无关。 */
static void settings_refresh_sound(void)
{
    if (s_sound_status == NULL) {
        return;
    }
    const uint8_t idx = config_store_get_sound_preset();
    lv_label_set_text(s_sound_status,
                      (idx < SOUND_PRESET_COUNT) ? sound_preset_name(idx) : "未选");
}

/* 歌词开关格子：点击切换总开关，并让控制器重新加载/释放当前歌曲歌词。
   歌词的实际加载在控制器任务里做（读 SD 约几十 ms），不在 LVGL 任务同步执行。 */
#if CONFIG_LYRICS
static void lyrics_cell_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) {
        return;
    }
    bool on = !config_store_get_lyrics();
    config_store_set_lyrics(on);
    player_controller_reload_lyrics();
    settings_refresh_lyrics();
    ESP_LOGI(TAG, "lyrics switch -> %d", (int)on);
}
#endif

/* 自动息屏超时（config_store 配置）：不在此页展示，后续放独立的不常用
   设置页（见 FUTURE_PLAN 第 5 点），此处仅保留配置存取。 */

/* 播放状态轮询（player_ticker，500ms）：只用来对齐歌词状态文字。
   ⚠ 2026-12-13：回放增益/选择 EQ 两格按用户要求删除，本回调不再读增益数据。 */
static void settings_player_tick_cb(const player_controller_status_t *st,
                                    void *ctx)
{
    (void)st;
    (void)ctx;
    /* 歌词状态：切歌后控制器会异步解析/释放歌词，这里每 tick 对齐文字
       （内部只在状态变化时改 label） */
    settings_refresh_lyrics();
}

/* 配置变更回调（config_store 通知）：外部入口修改配置后同步本页显示 */
static void settings_config_changed_cb(void *ctx)
{
    (void)ctx;
    settings_refresh_loop();
    settings_refresh_shuffle();
    settings_refresh_sleep();
    /* 歌词开关（全局键）：外部入口修改后同步文字 */
    settings_refresh_lyrics();
    /* 音效方案（QYOS 移植）：其它入口改完后经变更回调同步到本页 */
    settings_refresh_sound();
}

/* 每秒刷新睡眠剩余时间 */
static void sleep_status_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    settings_refresh_sleep();
}

/* ------------------------------------------------------------------ */
/* 格子交互事件                                                        */
/* ------------------------------------------------------------------ */

/* 播放模式格子：点击在 全部循环 → 单曲循环 → 列表循环 间轮换。
   player_controller_set_loop_mode 内部会写 NVS 并通知 config_store 回调。
   ⚠ 取当前值用 config_store（不是 player_controller_get_loop_mode）：切换配置
   槽位后控制器的循环模式是异步应用的，紧接着点击会从"上一个槽位的模式"起算。 */
static void loop_cell_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) {
        return;
    }
    player_loop_mode_t mode = (player_loop_mode_t)config_store_get_loop_mode();
    mode = (player_loop_mode_t)(((int)mode + 1) % 3);
    player_controller_set_loop_mode(mode);
    ESP_LOGI(TAG, "loop mode -> %d", (int)mode);
    settings_refresh_loop();
}

/* 顺序/随机播放格子：点击切换并持久化。
   经 player_controller_set_shuffle 生效：关闭→开启时会重新生成随机位置
   并定位到当前歌曲（"重新开始随机播放"），随后下一曲/上一曲走随机序列。 */
static void shuffle_cell_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) {
        return;
    }
    /* ⚠ 当前值读 config_store（切换配置槽位后控制器是异步应用的；两者平时
       一致：player_cmd_set_shuffle 会把结果写回 config_store） */
    bool on = !config_store_get_shuffle();
    player_controller_set_shuffle(on);
    ESP_LOGI(TAG, "shuffle -> %d", (int)on);
    settings_refresh_shuffle();
}

/* 睡眠定时格子：
   - 点击：在档位（15/30/45/60/90/120/180/240 分钟）间轮换，并保存为
     默认睡眠时长（NVS）；当前关闭时从第一档（15 分钟）开始；
   - 长按：当前开启 → 关闭；当前关闭 → 切到默认睡眠时长（初始 45 分钟）。
     长按属"开关"操作，用 Toast 弹反馈（已关闭 / XX分钟后停止播放）。
   ⚠ 长按后松开 LVGL 仍会发送 CLICKED，需用 s_sleep_long_pressed 忽略。 */
static void sleep_cell_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);

    if (code == LV_EVENT_PRESSED) {
        /* 一次新的按压：复位长按标志 */
        s_sleep_long_pressed = false;
        return;
    }

    if (code == LV_EVENT_LONG_PRESSED) {
        s_sleep_long_pressed = true;
        if (sleep_timer_is_active()) {
            sleep_timer_set(0);                      /* 长按：关闭 */
            ESP_LOGI(TAG, "sleep timer off (long press)");
            /* Toast 反馈：关闭成功 */
            ui_toast_show("已关闭睡眠定时器");
        } else {
            uint32_t def = config_store_get_sleep_default_min();
            sleep_timer_set(def);                    /* 长按：切到默认时长 */
            ESP_LOGI(TAG, "sleep timer -> default %u min (long press)",
                     (unsigned)def);
            /* Toast 反馈：开启成功，提示几分钟后停止播放 */
            char buf[48];
            snprintf(buf, sizeof(buf), "%u分钟后停止播放", (unsigned)def);
            ui_toast_show(buf);
        }
        settings_refresh_sleep();
        return;
    }

    if (code == LV_EVENT_CLICKED) {
        if (s_sleep_long_pressed) {
            /* 长按后的点击：忽略，防止长按切 Off 后松手又切回档位 */
            s_sleep_long_pressed = false;
            return;
        }
        uint32_t cur = sleep_timer_get_minutes();
        uint32_t next = SLEEP_STEPS[0];
        if (cur != 0) {
            /* 在档位表中找当前位置，向后轮换；不在表中（异常值）从头开始 */
            for (size_t i = 0; i < SLEEP_STEP_COUNT; i++) {
                if (SLEEP_STEPS[i] == cur) {
                    next = SLEEP_STEPS[(i + 1) % SLEEP_STEP_COUNT];
                    break;
                }
            }
        }
        sleep_timer_set(next);
        config_store_set_sleep_default_min(next);   /* 保存为默认时长 */
        ESP_LOGI(TAG, "sleep timer -> %u min", (unsigned)next);
        settings_refresh_sleep();
        return;
    }
}

/* 更多功能格子（第 4 格）：弹出里世界功能说明 + 「重启」按钮。
   2026-11 用户要求把设置菜单里的「USB传歌」、时间与日期里的「WiFi对时」
   收进这里统一入口（两者都需要网络或独占 SD 卡，必须切到里世界分支完成）。
   弹窗实现与重启动作复用「前往里世界」确认弹窗（settings_inner_confirm.c）。 */
static void more_cell_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) {
        return;
    }
    settings_menu_show_more_features();
}

/* 音效方案格子（QYOS fw 1.6.4 移植）：打开 3 个内置音效预设弹窗
   （见 ui/sound_preset_popup.c，参数来自 core/hardware/audio/sound_preset.c） */
static void sound_cell_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) {
        return;
    }
    sound_preset_popup_toggle();
}

/* 时钟格子（第 6 格，2026-12）：点击后立即显示 EVA 风格时钟表盘（锁屏），
   不需要等无操作屏幕超时。双键同时按下直接回到正常亮屏界面。 */
static void clock_cell_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) {
        return;
    }
    watchface_request_lock();
    ESP_LOGI(TAG, "clock cell clicked -> show watchface");
}

/* 输出设置格子已整体移走：2026-12-13 按用户要求搬到设置菜单「音频输出」页
   （输出模式子菜单 + DAC 滤波子菜单 + 耳机增益），见
   ui/settings/settings_page_audio.c。本页不再有这一格。 */

/* 耳机增益格子已移走：2026-12-13 按用户要求搬到「设置菜单 → 音频输出」页，
   在那里是**直接一行、点按轮换**（不设子菜单），见
   ui/settings/settings_page_audio.c 的 hp_gain_row_cb()。本页不再有这一格。 */

/* ------------------------------------------------------------------ */
/* 格子构建辅助                                                        */
/* ------------------------------------------------------------------ */

/* 创建九宫格格子：默认无边框无背景，按下（pressed）时黄色背景。
   内容由调用方添加（图标 + 一行状态文字）。
   ⚠ 2026-11 起实现移到 ui/grid_common.c（与「更多功能」页共用同一份几何），
     这里只保留一行包装，免得调用点全改。 */
static inline lv_obj_t *settings_cell_create(lv_obj_t *grid)
{
    return ui_grid_cell_create(grid);
}

/* 图标标签（字体由调用方指定）：
   - &lv_font_montserrat_24：LVGL 内置，含 PUA 区图标字形（如 ↻ / ⇄），也含
     少量常用符号（• 等），但**没有**几何图形/杂项符号；
   - UI_SMALL_FONT：20px **内嵌位图**字体（system_smaller_font）。2026-11 起九宫格全部
     改成自绘图标，这条路只留给"实在没有图标、只能排两行文字"的场合（行高 23，两行 46）。
   - UI_SYSTEM_FONT：24px NPF 全字库。两类内容只能用它：① NPF 才有的符号字形（如 ❖ U+2756）；
     ② **自绘图标**（assets/icons 下的 PNG 经 tools/font/npf_build.py 烘成 U+E000 起的 PUA 字形，见 font_icons.h）；Montserrat 与 20px 内嵌小字体都没有这些码位，会画成方框。
   ⚠ 两行文字图标不能换成 24px 的 UI_SYSTEM_FONT：NPF 全字库 24px 行高 32，两行 64px
     远超 UI_GRID_ICON_H(48)；UI_SMALL_FONT 是 20px 点阵（行高 23），两行 46px 正好。
     单行图标（❖ / ICON_*）用 24px 没问题。
   ⚠ 图标字形只在字体分区（spiffs/system.npf）：换图标后必须同时刷它
     （esptool write-flash 0x600000 spiffs\system.npf），只刷固件时这些 PUA 码位是空白。
   ⚠ 换行只能用 "\n"：LVGL 只认 \n 为换行符，"\r\n" 里的 \r 会被当成普通
     字符排版，表现为字间多出一段空隙。 */
static lv_obj_t *settings_icon_label_create(lv_obj_t *cell, const char *icon,
                                            const lv_font_t *font)
{
    /* 2026-11：图标区/图标标签的实现移到 ui/grid_common.c（与更多功能页共用） */
    return ui_grid_cell_icon(cell, icon, font);
}

/* 状态文字（一行）：
   - ascii=true 用 LVGL 内置 Montserrat（OFF / 剩余 MM:SS 等纯数字冒号，紧凑）；
   - ascii=false 用系统字体 UI_SYSTEM_FONT（中文，或中英混排的文本）。
   ⚠ 只要文本里可能出现中文（哪怕只在某个状态下出现，如歌词的"无歌词"），
   就必须走 ascii=false 的系统字体：Montserrat 是纯 ASCII 字体，
   没有中文字形，无论完整字库是否开启都会画成方框（完整字库只影响
   UI_SYSTEM_FONT 指向哪个文件，不会给内置字体补字）。
   返回句柄供刷新。 */
static lv_obj_t *settings_status_label_create(lv_obj_t *cell, bool ascii)
{
    /* 2026-11：状态文字创建也走 ui/grid_common.c（字体规则见该文件注释） */
    return ui_grid_cell_status(cell, ascii);
}

/* ------------------------------------------------------------------ */
/* 页面创建                                                            */
/* ------------------------------------------------------------------ */

lv_obj_t *settings_page_create(lv_obj_t *tv)
{
    lv_obj_t *page = lv_tabview_add_tab(tv, "");
    ui_page_style(page);
    /* 深灰圆角卡片 + 3×3 网格：几何与「更多功能」页完全一致（ui/grid_common.h）。
       卡片左右/下留 15px 黑边、上边距 6px（与状态栏贴近）。 */
    lv_obj_t *card = ui_grid_card_create(page);
    lv_obj_t *grid = ui_grid_create(card);

    /* 格子 1：播放模式（图标随模式切换，文字直接显示当前循环方式，一行） */
    lv_obj_t *loop_cell = settings_cell_create(grid);
    s_loop_icon = settings_icon_label_create(loop_cell, LV_SYMBOL_LOOP,
                                             &lv_font_montserrat_24);
    s_loop_status = settings_status_label_create(loop_cell, false);
    settings_refresh_loop();
    lv_obj_add_event_cb(loop_cell, loop_cell_cb, LV_EVENT_CLICKED, NULL);

    /* 格子 2：顺序/随机播放（点击切换，图标随状态切换：
       顺序 "AZ" 文字 / 随机 LV_SYMBOL_SHUFFLE） */
    lv_obj_t *shuffle_cell = settings_cell_create(grid);
    s_shuffle_icon = settings_icon_label_create(shuffle_cell, "AZ",
                                                &lv_font_montserrat_24);
    s_shuffle_status = settings_status_label_create(shuffle_cell, false);
    settings_refresh_shuffle();
    lv_obj_add_event_cb(shuffle_cell, shuffle_cell_cb, LV_EVENT_CLICKED, NULL);

    /* 格子 3：睡眠定时（图标 U+E001 = ic_sleep_timer.png，见 font_icons.h；
       OFF/剩余 MM:SS；点击轮换档位 + 保存默认；长按 关闭/默认时长） */
    lv_obj_t *sleep_cell = settings_cell_create(grid);
    settings_icon_label_create(sleep_cell, ICON_SLEEP_TIMER, UI_SYSTEM_FONT);
    s_sleep_status = settings_status_label_create(sleep_cell, true);
    settings_refresh_sleep();
    /* 需同时监听 PRESSED（复位长按标志）、CLICKED（轮换）、LONG_PRESSED（开关） */
    lv_obj_add_event_cb(sleep_cell, sleep_cell_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(sleep_cell, sleep_cell_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(sleep_cell, sleep_cell_cb, LV_EVENT_LONG_PRESSED, NULL);

    /* ⚠ 2026-12-13 按用户要求删掉三格：「EQ 选择」「回放增益」「配置切换」。
       - 音频侧的 EQ / 回放增益实现与 NVS 配置都保留（回放增益仍按配置生效），
         只是本页不再有入口；
       - 配置插槽切换、EQ 选择弹窗与电脑版工具模块已于 2026-12-18 连同
         无入口的代码一起删除；
       - 「更多功能」固定在第 9 格（右下角）。
       ✅ 2026-12-13 合并 QYOS 移植：新增「音效方案」（第 5 格），
          因此本页共 5 个内容格 + 3 个空位（第 6~8 格）+ 右下角「更多功能」。
          （「输出设置」「耳机增益」两格当天都按用户要求搬到了
            设置菜单 →「音频输出」页，本页不再有音频输出相关格子。） */

    /* 格子 4（左中）：歌词总开关（2026-12）。
       图标 = ic_lyrics.png 烘成的 U+E00F（ICON_LYRICS，见 font_icons.h），
       必须用 UI_SYSTEM_FONT 才显示；
       下方状态文字：歌词关闭 / 歌词开启 / 无歌词 / 无效歌词。
       点击只切换配置并投递重载命令，实际读 SD 在控制器任务里完成。 */
#if CONFIG_LYRICS
    lv_obj_t *lyrics_cell = settings_cell_create(grid);
    settings_icon_label_create(lyrics_cell, ICON_LYRICS, UI_SYSTEM_FONT);
    s_lyrics_status = settings_status_label_create(lyrics_cell, false);
    settings_refresh_lyrics();
    lv_obj_add_event_cb(lyrics_cell, lyrics_cell_cb, LV_EVENT_CLICKED, NULL);
#else
    settings_cell_create(grid);   /* 歌词功能未编译：保留空位 */
#endif

    /* 格子 5（中中）：音效方案（QYOS fw 1.6.4 移植）。
       图标用内置字体的喇叭符号（LV_SYMBOL_AUDIO）：NPF 里没有"音效"专用 PUA
       字形，而 ICON_EQ 属于 EQ 语义、本页已无 EQ 入口，容易被误认成原来那格。
       下方文字显示当前方案（原声直出 / 润泽人声 / 古典交响），未选时显示"未选"。
       点击弹出 3 个内置方案（见 ui/sound_preset_popup.c）。 */
    lv_obj_t *sound_cell = settings_cell_create(grid);
    settings_icon_label_create(sound_cell, LV_SYMBOL_AUDIO,
                               &lv_font_montserrat_24);
    s_sound_status = settings_status_label_create(sound_cell, false);
    settings_refresh_sound();
    lv_obj_add_event_cb(sound_cell, sound_cell_cb, LV_EVENT_CLICKED, NULL);

    /* 格子 6（2026-12）：时钟（EVA 风格表盘/锁屏）。点击立即显示时钟；
       无操作屏幕超时同样会进入表盘（见 power_service auto_off 回调）。
       图标区用系统字体的中文「时钟」（两字一行），状态文字"点击显示"。
       本格加入后空位只剩 7~8 两格，「更多功能」仍在第 9 格右下角。 */
    lv_obj_t *clock_cell = settings_cell_create(grid);
    settings_icon_label_create(clock_cell, "时钟", UI_SYSTEM_FONT);
    lv_obj_t *clock_status = settings_status_label_create(clock_cell, false);
    lv_label_set_text(clock_status, "点击显示");
    lv_obj_add_event_cb(clock_cell, clock_cell_cb, LV_EVENT_CLICKED, NULL);

    /* 格子 7~8：空位（把「更多功能」顶到右下角第 9 格）。
       ⚠ 「输出设置」格子 2026-12-13 已整体移到设置菜单「音频输出」页。 */
    settings_cell_create(grid);
    settings_cell_create(grid);

    /* 格子 9（右下角，固定）：更多功能（2026-11）。图标 = ic_more.png 烘成的
       U+E000（九宫格形），下方文字"更多功能"用系统字体（中文）。
       点击弹出说明弹窗：列出里世界提供的功能（WiFi对时 / USB传歌）并提供
       「重启」按钮（复用「前往里世界」确认弹窗与重启流程）。
       ⚠ 2026-11 前这里是静态占位「扩展功能」；它是两个"要切里世界"功能的
       唯一入口（设置菜单根页面的 USB传歌行、时间与日期页的 WiFi对时行已删除）。 */
    lv_obj_t *more_cell = settings_cell_create(grid);
    settings_icon_label_create(more_cell, ICON_MORE, UI_SYSTEM_FONT);
    lv_obj_t *more_label = settings_status_label_create(more_cell, false);
    lv_label_set_text(more_label, "更多功能");
    lv_obj_add_event_cb(more_cell, more_cell_cb, LV_EVENT_CLICKED, NULL);

    /* 订阅播放状态轮询：切歌后刷新歌词状态文字 */
    player_ticker_subscribe(settings_player_tick_cb, NULL);

    /* 每秒刷新睡眠剩余时间（分:秒） */
    lv_timer_create(sleep_status_timer_cb, SLEEP_REFRESH_MS, NULL);

    /* 订阅配置变更：其它入口修改配置（如通知栏亮度）时同步本页显示 */
    config_store_register_cb(settings_config_changed_cb, NULL);

    ESP_LOGI(TAG, "settings page created (grid: loop/shuffle/sleep timer/lyrics/"
                  "sound preset/clock @6/more features @9)");
    return page;
}
