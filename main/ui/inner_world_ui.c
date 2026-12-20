#include "ui/inner_world_ui.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "core/fonts/system_font.h"
#include "core/hardware/audio/audio.h"
#include "core/hardware/display.h"
#include "core/storage/config_store.h"
#include "core/system/usb_device.h"
#include "core/system/usb_msc.h"
#include "core/system/usb_uac.h"
#include "core/ui/lvgl_port.h"
#include "core/utils/power_service.h"
#include "core/utils/task_psram.h"
#include "ui/confirm_dialog.h"
#include "ui/grid_common.h"
#include "ui/inner_world_play.h"
#include "ui/list_common.h"
#include "ui/notification_panel.h"
#include "ui/status_bar.h"
#include "ui/toast.h"

#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

/* idfc quickconfig（`idfc build -qc <名字>` 生成，声明在 idfc_buildconfig.json）：
   临时调试开关不走 Kconfig，启用/关闭都不触发 reconfigure。 */
#if defined(__has_include)
#  if __has_include("idfc_quickconfig.h")
#    include "idfc_quickconfig.h"
#  endif
#endif
#ifndef QCONF_INNER_USB_AUTOSTART
#define QCONF_INNER_USB_AUTOSTART 0
#endif

static const char *TAG = "inner_world";

/* ------------------------------------------------------------------ */
/* 布局与配色                                                           */
/* ------------------------------------------------------------------ */

#define IW_W  EXAMPLE_LCD_H_RES
#define IW_H  EXAMPLE_LCD_V_RES

#define IW_BG          lv_color_hex(0x000000)   /* 全屏底色：纯黑（不透明覆盖层） */
#define IW_CARD        lv_color_hex(0x1E1E1E)   /* 深灰卡片 */
#define IW_ACCENT      lv_color_hex(0xFFC000)   /* 强调色（主按钮）：黄 */
#define IW_TEXT        lv_color_white()
#define IW_DIM         lv_palette_main(LV_PALETTE_GREY)
#define IW_OK          lv_color_hex(0x7DE08A)

/* 两页的页面名（状态栏中间那行，随 tab 切换） */
#define IW_TITLE_GRID  "更多功能"
#define IW_TITLE_PLAY  "播放控制"

/* USB 传歌（MSC）全屏层的尺寸：沿用原来的居中卡片布局 */
#define IW_USB_CARD_W  400
#define IW_USB_CARD_H  240

/* 启动 USB 栈的任务参数：栈必须放内部 RAM（SDMMC/TinyUSB 初始化都要内部
   DMA 缓冲，PSRAM 栈任务在这类深调用里容易踩关缓存断言） */
#define IW_USB_TASK_STACK  (5 * 1024)
#define IW_USB_TASK_PRIO   5

/* 九宫格功能槽位编号（按下标索引到 s_cells[]，并决定排布顺序） */
typedef enum {
    IW_CELL_UAC = 0,     /* 1 号位：USB声卡（UAC2） */
    IW_CELL_USB_MSC,     /* 2 号位：USB传歌 */
    IW_CELL_RESTART,     /* 9 号位：回到播放器 */
    IW_CELL_COUNT
} iw_cell_id_t;

/* ------------------------------------------------------------------ */
/* 状态                                                                */
/* ------------------------------------------------------------------ */

static lv_obj_t *s_root = NULL;        /* 全屏根（tabview + 状态栏） */
static lv_obj_t *s_tv = NULL;          /* 两页 tabview（0=功能页 1=播放页） */
static lv_obj_t *s_grid_page = NULL;   /* 第 1 页 */

static iw_mode_t s_mode = IW_MODE_NONE;

/* 九宫格里受"模式占用"影响的格子（回到播放器始终可用） */
typedef struct {
    lv_obj_t *obj;
    const char *name;      /* Toast 里显示的功能名 */
    bool allow_in_mode;    /* 模式占用期间是否仍可点 */
} iw_cell_t;

static iw_cell_t s_cells[IW_CELL_COUNT];

/* ---- USB 传歌（MSC）全屏层：它有自己的界面，不切第 2 页 ---- */
static lv_obj_t *s_usb_root = NULL;
static lv_obj_t *s_usb_state = NULL;
static lv_obj_t *s_usb_detail = NULL;
static lv_timer_t *s_usb_poll_timer = NULL;
static volatile bool s_usb_starting = false;   /* 防止连点重复起任务 */

/* USB 声卡启动中标志（同理） */
static volatile bool s_uac_starting = false;

/* 模式轮询（500ms）：刷新播放页状态 + 把延迟的音量落盘 + EQ 名 */
static lv_timer_t *s_mode_timer = NULL;

/* ------------------------------------------------------------------ */
/* 小工具                                                              */
/* ------------------------------------------------------------------ */

/* 把 SD 卡容量格式化成 "32.0 GB" / "512 MB" */
static void format_capacity(uint64_t bytes, char *buf, size_t size)
{
    if (bytes >= (uint64_t)1024 * 1024 * 1024) {
        snprintf(buf, size, "%.1f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= (uint64_t)1024 * 1024) {
        snprintf(buf, size, "%llu MB", (unsigned long long)(bytes / (1024 * 1024)));
    } else {
        snprintf(buf, size, "容量未知");
    }
}

/* 模式名（Toast / 日志用） */
static const char *iw_mode_name(iw_mode_t mode)
{
    switch (mode) {
    case IW_MODE_UAC:
        return "USB声卡";
    case IW_MODE_MSC:
        return "USB传歌";
    default:
        return "";
    }
}

/* ------------------------------------------------------------------ */
/* 下拉控制中心（亮度 + 音量；蓝牙/设置按钮禁用）                        */
/* ------------------------------------------------------------------ */

/* 待落盘的 DAC 音量：拖动期间只改硬件，松手（或 500ms 静默）写一次 NVS。
   ⚠ 与 usb_uac_poll 同一套做法：nvs_commit 会关 5~20ms 外部
   缓存，拖动时每跨一档写一次会把 LVGL 帧预算吃穿（见 NVS_WRITE_BUDGET.md）。 */
static volatile bool s_dac_vol_pending = false;
static volatile uint8_t s_dac_vol = 0;

/* 控制中心读音量：统一读 audio 的当前档位（三个入口最终都写它） */
static uint8_t iw_ctrl_volume_get(void)
{
    return audio_get_volume_level();
}

/* 控制中心调音量：立即作用到 DAC 当前档位（USB 声卡的主机音量由 UAC
   自己管，这里只改本机档位）。 */
static void iw_ctrl_volume_set(uint8_t level)
{
    audio_set_volume_level(level);
    s_dac_vol = level;
    s_dac_vol_pending = true;
}

/* 松手/静默后落盘：写 USB 声卡模式的 NVS 键 */
static void iw_ctrl_volume_flush(void)
{
    if (!s_dac_vol_pending) {
        return;
    }
    s_dac_vol_pending = false;
    if (usb_uac_is_active()) {
        config_store_set_dac_volume(CONFIG_STORE_DAC_MODE_UAC, s_dac_vol);
    }
    /* 未进入任何模式：只改 DAC 当前档位，不落盘
       （进入模式时会被该模式记忆的音量覆盖，见 FUTURE_PLAN 第 59 点） */
}

/* ------------------------------------------------------------------ */
/* 回到播放器（表世界）                                                  */
/* ------------------------------------------------------------------ */

/* 重启前的收尾：停掉正在工作的 DAC 模式 → 关 DAC。
   ⚠ 顺序不能反（用户 2026-11 明确要求"重启到另一个世界前先停 CS43131"）：
     · USB 声卡：先让播放任务停下来，否则它还在往 I2S 写，会打断下面
       audio_shutdown 的 pop-free 掉电序列（耳机里会"咔哒"一声）；
     · 最后才关 DAC（软斜坡静音 → 关耳放 → 关 ASP → 关晶振 → 停 I2S）。 */
static void iw_shutdown_before_switch(void)
{
    if (usb_uac_is_active()) {
        usb_uac_stop();
    }
    if (audio_is_initialized()) {
        audio_shutdown();
    }
}

/* 确认后的动作：铺加载层并刷一帧（复位期间 AMOLED 不清屏，这帧会一直留到
   播放器画出第一帧）→ 停 DAC → 重启。 */
static void iw_restart_ok_cb(void *arg)
{
    (void)arg;
    ui_busy_show("正在回到播放器");
    lv_refr_now(NULL);

    iw_shutdown_before_switch();

    ESP_LOGI(TAG, "回到播放器：重启（请求位已清 → 播放器分支）");
    vTaskDelay(pdMS_TO_TICKS(150));   /* 让日志先出去 */
    esp_restart();
}

void inner_world_ui_request_restart(void)
{
    ui_confirm_cfg_t cfg = {
        .title = "回到播放器",
        .body = (usb_msc_is_active() || s_mode == IW_MODE_MSC) ?
                    "请先在电脑上安全弹出 SD 卡，\n再重启回到播放器。" :
                    "切换需要重启，\n当前模式会停止。",
        .ok_text = "重启",
        .ok_cb = iw_restart_ok_cb,
    };
    ui_confirm_show(&cfg);
}

/* ------------------------------------------------------------------ */
/* 第 1 页：九宫格                                                      */
/* ------------------------------------------------------------------ */

/* 进入 DAC 模式后禁用其它格子：置灰（点击仍能收到 → 弹 Toast） */
static void iw_apply_mode_to_grid(void)
{
    for (int i = 0; i < IW_CELL_COUNT; i++) {
        if (s_cells[i].obj == NULL) {
            continue;
        }
        const bool dim = (s_mode != IW_MODE_NONE) && !s_cells[i].allow_in_mode;
        ui_grid_cell_set_dimmed(s_cells[i].obj, dim);
    }
}

/* ------------------------------------------------------------------ */
/* USB 声卡（UAC2）                                                     */
/* ------------------------------------------------------------------ */

/* USB 声卡启动任务：UAC 初始化（音频 + TinyUSB）不能放 LVGL 回调里同步做 */
static void iw_uac_start_task(void *arg)
{
    (void)arg;
    /* 先让"正在启动 USB…"这一帧画出来，再去做阻塞的初始化 */
    vTaskDelay(pdMS_TO_TICKS(80));

    usb_uac_result_t result = usb_uac_start();

    if (lvgl_port_lock(-1)) {
        s_uac_starting = false;
        if (result != USB_UAC_OK) {
            ESP_LOGE(TAG, "USB 声卡启动失败：%s", usb_uac_result_text(result));
            ui_toast_show(usb_uac_result_text(result));
            inner_world_ui_set_mode(IW_MODE_NONE);
        } else {
            inner_world_play_refresh();
        }
        lvgl_port_unlock();
    } else {
        s_uac_starting = false;
    }

    /* ⚠ 本任务由 xTaskCreatePinnedToCore() **动态**创建（栈在内部 RAM），
       必须用普通 vTaskDelete(NULL)。
       曾误用 task_psram_delete_self()（内部是 vTaskDeleteWithCaps）：它按
       "静态创建"回收栈/TCB，而动态任务没有静态缓冲可拿，于是命中
       IDF `esp_additions/idf_additions.c` 的
         assert failed: prvTaskDeleteWithCaps (xResult == pdTRUE)
       —— 表现就是"点进 USB声卡 → 几声沙沙声（DAC 被复位）→ 立刻重启"。
       只有 task_psram_create_stack() 创建的任务才能用 task_psram_delete_*。 */
    vTaskDelete(NULL);
}

static void iw_start_uac(void)
{
    if (usb_uac_is_active()) {
        inner_world_ui_set_mode(IW_MODE_UAC);
        return;
    }
    if (s_uac_starting) {
        return;
    }
    if (usb_device_installed()) {
        ui_toast_show("USB 已被其它模式占用");
        return;
    }
    s_uac_starting = true;
    inner_world_ui_set_mode(IW_MODE_UAC);

    BaseType_t ok = xTaskCreatePinnedToCore(iw_uac_start_task, "usb_uac_start",
                                            IW_USB_TASK_STACK, NULL,
                                            IW_USB_TASK_PRIO, NULL, 1);
    if (ok != pdPASS) {
        s_uac_starting = false;
        ESP_LOGE(TAG, "创建 USB 声卡启动任务失败");
        ui_toast_show("内存不足，无法启动 USB 声卡");
        inner_world_ui_set_mode(IW_MODE_NONE);
        return;
    }
    ESP_LOGI(TAG, "进入 USB 声卡（启动中）");
}

/* ------------------------------------------------------------------ */
/* USB 传歌（MSC）：独立的惰性全屏层                                     */
/* ------------------------------------------------------------------ */

/* 全屏层的「回到播放器」按钮回调：包一层，与九宫格第 9 格走同一个确认流程 */
static void iw_usb_restart_cb(lv_event_t *e)
{
    (void)e;
    inner_world_ui_request_restart();
}

static void usb_ui_create(void)
{
    if (s_usb_root != NULL) {
        return;
    }

    s_usb_root = lv_obj_create(lv_screen_active());
    lv_obj_set_size(s_usb_root, IW_W, IW_H);
    lv_obj_set_pos(s_usb_root, 0, 0);
    lv_obj_set_style_bg_color(s_usb_root, IW_BG, 0);
    lv_obj_set_style_bg_opa(s_usb_root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_usb_root, 0, 0);
    lv_obj_set_style_radius(s_usb_root, 0, 0);
    lv_obj_set_style_pad_all(s_usb_root, 0, 0);
    lv_obj_clear_flag(s_usb_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(s_usb_root, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(s_usb_root, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *title = lv_label_create(s_usb_root);
    lv_label_set_text(title, "USB传歌");
    lv_obj_set_style_text_font(title, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(title, IW_TEXT, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 24);

    lv_obj_t *sub = lv_label_create(s_usb_root);
    lv_label_set_text(sub, "SD 卡已作为 U 盘连接到电脑");
    lv_obj_set_style_text_font(sub, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(sub, IW_DIM, 0);
    lv_obj_align(sub, LV_ALIGN_TOP_MID, 0, 60);

    /* 中间信息卡：状态 + 容量 + 两条操作提示 */
    lv_obj_t *card = lv_obj_create(s_usb_root);
    lv_obj_set_size(card, IW_USB_CARD_W, IW_USB_CARD_H);
    lv_obj_align(card, LV_ALIGN_TOP_MID, 0, 100);
    lv_obj_set_style_bg_color(card, IW_CARD, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 16, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 0, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(card, LV_SCROLLBAR_MODE_OFF);

    s_usb_state = lv_label_create(card);
    lv_label_set_text(s_usb_state, "正在启动 USB…");
    lv_obj_set_style_text_font(s_usb_state, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(s_usb_state, IW_ACCENT, 0);
    lv_obj_align(s_usb_state, LV_ALIGN_TOP_MID, 0, 16);

    s_usb_detail = lv_label_create(card);
    lv_label_set_text(s_usb_detail, "");
    lv_obj_set_style_text_font(s_usb_detail, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(s_usb_detail, IW_DIM, 0);
    lv_obj_set_style_text_align(s_usb_detail, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_usb_detail, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_usb_detail, 352);
    lv_obj_align(s_usb_detail, LV_ALIGN_TOP_MID, 0, 54);

    /* 两条操作提示：各占**一整行、不换行**（label 不设宽度 → 按文本自适应，
       用 TOP_MID 居中）。原先把长句设成 352px 换行，折行后第二行会压到卡片
       底部、被「回到播放器」按钮盖住（2026-11 用户截图反馈）。 */
    lv_obj_t *hint1 = lv_label_create(card);
    lv_label_set_text(hint1, "若电脑未识别请把插头翻面");
    lv_obj_set_style_text_font(hint1, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(hint1, IW_DIM, 0);
    lv_obj_align(hint1, LV_ALIGN_TOP_MID, 0, 100);

    lv_obj_t *hint2 = lv_label_create(card);
    lv_label_set_text(hint2, "传完请安全弹出再点下方按钮");
    lv_obj_set_style_text_font(hint2, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(hint2, IW_DIM, 0);
    lv_obj_align(hint2, LV_ALIGN_TOP_MID, 0, 140);

    lv_obj_t *btn = lv_obj_create(s_usb_root);
    lv_obj_set_size(btn, 260, 56);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, 0, -28);
    lv_obj_set_style_bg_color(btn, IW_ACCENT, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, lv_palette_darken(LV_PALETTE_YELLOW, 1),
                              LV_STATE_PRESSED);
    lv_obj_set_style_radius(btn, 14, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(btn, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    /* 确认框与重启动作走统一入口（与第 9 格完全一致） */
    lv_obj_add_event_cb(btn, iw_usb_restart_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *btn_lbl = lv_label_create(btn);
    lv_label_set_text(btn_lbl, "回到播放器");
    lv_obj_set_style_text_font(btn_lbl, UI_SYSTEM_FONT, 0);
    lv_obj_set_style_text_color(btn_lbl, lv_color_black(), 0);
    lv_obj_center(btn_lbl);

    ESP_LOGI(TAG, "USB 传歌界面已创建");
}

/* USB 模式状态轮询：电脑挂载/卸载时更新主状态文字 */
static void iw_usb_poll_cb(lv_timer_t *timer)
{
    (void)timer;
    if (s_usb_state == NULL) {
        return;
    }
    if (usb_msc_host_mounted()) {
        lv_label_set_text(s_usb_state, "电脑已连接，可以开始传歌");
        lv_obj_set_style_text_color(s_usb_state, IW_OK, 0);
    } else {
        lv_label_set_text(s_usb_state, "等待电脑识别…");
        lv_obj_set_style_text_color(s_usb_state, IW_ACCENT, 0);
    }
}

/* USB 栈启动完成（LVGL 上下文，持锁） */
static void iw_usb_start_done(usb_msc_result_t result)
{
    s_usb_starting = false;

    if (result != USB_MSC_OK) {
        ESP_LOGE(TAG, "USB 传歌启动失败：%s", usb_msc_result_text(result));
        ui_toast_show(usb_msc_result_text(result));
        if (s_usb_root != NULL) {
            lv_obj_add_flag(s_usb_root, LV_OBJ_FLAG_HIDDEN);
        }
        inner_world_ui_set_mode(IW_MODE_NONE);
        inner_world_ui_show();
        return;
    }

    /* 成功：USB 模式不退出，且**禁止自动息屏**（息屏后会再触发"超时关机"，
       而 USB 传歌通常没有触摸操作）。传歌期间允许屏幕一直亮着。 */
    power_service_set_hold_awake(true);

    /* 成功：显示容量，切换到"等待电脑"状态，并开始轮询挂载状态 */
    char cap[24];
    format_capacity(usb_msc_capacity_bytes(), cap, sizeof(cap));
    if (s_usb_detail != NULL) {
        lv_label_set_text_fmt(s_usb_detail, "容量 %s", cap);
    }
    lv_label_set_text(s_usb_state, "等待电脑识别…");
    lv_obj_set_style_text_color(s_usb_state, IW_ACCENT, 0);

    if (s_usb_poll_timer == NULL) {
        s_usb_poll_timer = lv_timer_create(iw_usb_poll_cb, 500, NULL);
    }
    ESP_LOGI(TAG, "USB 传歌界面就绪（容量 %s）", cap);
}

/* 启动 USB 栈的任务：SD 初始化 + TinyUSB 安装都不能在 LVGL 回调里同步做 */
static void iw_usb_start_task(void *arg)
{
    (void)arg;
    /* 先让"正在启动 USB…"这一帧画出来，再去做阻塞的初始化 */
    vTaskDelay(pdMS_TO_TICKS(80));

    usb_msc_result_t result = usb_msc_start();

    if (lvgl_port_lock(-1)) {
        iw_usb_start_done(result);
        lvgl_port_unlock();
    } else {
        s_usb_starting = false;
    }
    vTaskDelete(NULL);
}

static void iw_start_usb_msc(void)
{
    usb_ui_create();
    lv_obj_move_foreground(s_usb_root);
    lv_obj_clear_flag(s_usb_root, LV_OBJ_FLAG_HIDDEN);
    inner_world_ui_set_mode(IW_MODE_MSC);

    /* 已经在跑（理论上不会走到，USB 模式不退出）：直接显示界面即可 */
    if (usb_msc_is_active()) {
        iw_usb_poll_cb(NULL);
        return;
    }
    if (s_usb_starting) {
        return;
    }
    s_usb_starting = true;

    if (s_usb_state != NULL) {
        lv_label_set_text(s_usb_state, "正在启动 USB…");
        lv_obj_set_style_text_color(s_usb_state, IW_ACCENT, 0);
    }
    if (s_usb_detail != NULL) {
        lv_label_set_text(s_usb_detail, "");
    }

    BaseType_t ok = xTaskCreatePinnedToCore(iw_usb_start_task, "usb_msc_start",
                                            IW_USB_TASK_STACK, NULL,
                                            IW_USB_TASK_PRIO, NULL, 1);
    if (ok != pdPASS) {
        s_usb_starting = false;
        ESP_LOGE(TAG, "创建 USB 启动任务失败");
        ui_toast_show("内存不足，无法启动 USB 传歌");
        lv_obj_add_flag(s_usb_root, LV_OBJ_FLAG_HIDDEN);
        inner_world_ui_set_mode(IW_MODE_NONE);
        inner_world_ui_show();
    }
    ESP_LOGI(TAG, "进入 USB 传歌（启动中）");
}

/* ------------------------------------------------------------------ */
/* 九宫格点击（统一入口）                                                */
/* ------------------------------------------------------------------ */

static void iw_cell_click_cb(lv_event_t *e)
{
    const iw_cell_id_t id = (iw_cell_id_t)(intptr_t)lv_event_get_user_data(e);
    const iw_cell_t *cell = &s_cells[id];

    /* 已被某个模式占用：只弹提示（回到播放器 除外）。
       ⚠ Toast 是"内容自适应宽度"（LV_SIZE_CONTENT），文字太长会顶到屏幕边，
         所以这里只留 13 个字左右（24px×13 ≈ 312px + 内边距/倒计时环 ≈ 380px）。 */
    if (s_mode != IW_MODE_NONE && !cell->allow_in_mode) {
        char buf[64];
        snprintf(buf, sizeof(buf), "已进入%s，切换需重启", iw_mode_name(s_mode));
        ui_toast_show(buf);
        ESP_LOGI(TAG, "cell '%s' blocked (mode=%s)", cell->name,
                 iw_mode_name(s_mode));
        return;
    }

    switch (id) {
    case IW_CELL_UAC:
        iw_start_uac();
        break;
    case IW_CELL_USB_MSC:
        iw_start_usb_msc();
        break;
    case IW_CELL_RESTART:
    default:
        inner_world_ui_request_restart();
        break;
    }
}

/* 创建格子并登记（icon 字体：LV_SYMBOL_* 用 Montserrat24，ICON_* 用系统字体） */
static void iw_cell_add(lv_obj_t *grid, iw_cell_id_t id, const char *icon,
                        const lv_font_t *icon_font, const char *text,
                        lv_coord_t letter_space, bool allow_in_mode)
{
    lv_obj_t *cell = ui_grid_cell_create(grid);
    ui_grid_cell_icon(cell, icon, icon_font);
    ui_grid_cell_text(cell, text, letter_space);
    lv_obj_add_flag(cell, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(cell, iw_cell_click_cb, LV_EVENT_CLICKED,
                        (void *)(intptr_t)id);

    s_cells[id].obj = cell;
    s_cells[id].name = text;
    s_cells[id].allow_in_mode = allow_in_mode;
}

/* ------------------------------------------------------------------ */
/* 第 1 页创建                                                          */
/* ------------------------------------------------------------------ */

static void iw_grid_page_create(void)
{
    s_grid_page = lv_tabview_add_tab(s_tv, "");
    ui_page_style(s_grid_page);

    /* 深灰圆角卡片 + 3×3 网格（几何与播放器「播放设置」页完全一致，
       见 ui/grid_common.h） */
    lv_obj_t *card = ui_grid_card_create(s_grid_page);
    lv_obj_t *grid = ui_grid_create(card);

    /* 1 号位：USB 声卡（UAC2 48k/24bit 立体声） */
    iw_cell_add(grid, IW_CELL_UAC, LV_SYMBOL_AUDIO, &lv_font_montserrat_24,
                "USB声卡", 0, false);

    /* 2 号位：USB传歌（把 SD 卡以裸块设备交给 TinyUSB MSC） */
    iw_cell_add(grid, IW_CELL_USB_MSC, LV_SYMBOL_USB, &lv_font_montserrat_24,
                "USB传歌", 0, false);

    /* 3~8 号位：空（原 WiFi对时/蓝牙接收/DAC EQ 格已删除） */
    ui_grid_cell_create(grid);
    ui_grid_cell_create(grid);
    ui_grid_cell_create(grid);
    ui_grid_cell_create(grid);
    ui_grid_cell_create(grid);
    ui_grid_cell_create(grid);

    /* 9 号位：回到播放器（世界请求位已被 app_main 消费 → 重启即回播放器分支）。
       ⚠ 文字宽 120px > 格子 116px，字距收到 -1px 才放得下。 */
    iw_cell_add(grid, IW_CELL_RESTART, LV_SYMBOL_POWER, &lv_font_montserrat_24,
                "回到播放器", -1, true);

}

/* ------------------------------------------------------------------ */
/* 模式 / 页面切换                                                      */
/* ------------------------------------------------------------------ */

/* 状态栏中间的页面名随 tab 同步 */
static void iw_sync_page_title(void)
{
    if (s_tv == NULL) {
        return;
    }
    ui_status_bar_set_title((lv_tabview_get_tab_act(s_tv) == 1) ? IW_TITLE_PLAY
                                                               : IW_TITLE_GRID);
}

/* 手势翻页触发（VALUE_CHANGED）；程序化 set_act 不会发这个事件，
   所以 set_act 之后要显式调 iw_sync_page_title()。 */
static void iw_tabs_changed_cb(lv_event_t *e)
{
    (void)e;
    iw_sync_page_title();
}

void inner_world_ui_set_mode(iw_mode_t mode)
{
    const bool entering_dac = (mode == IW_MODE_UAC);

    s_mode = mode;
    iw_apply_mode_to_grid();
    inner_world_play_set_mode(mode);

    if (s_tv == NULL) {
        return;
    }
    if (entering_dac) {
        /* 进入 DAC 模式：切到播放页（带滑动动画，与用户手势翻页观感一致） */
        lv_tabview_set_act(s_tv, 1, LV_ANIM_ON);
        iw_sync_page_title();
    } else if (mode == IW_MODE_NONE) {
        lv_tabview_set_act(s_tv, 0, LV_ANIM_ON);
        iw_sync_page_title();
    }
    ESP_LOGI(TAG, "mode -> %s", iw_mode_name(mode)[0] != '\0'
                                     ? iw_mode_name(mode) : "none");
}


/* 500ms 模式轮询：刷新播放页 + 把延迟的音量落盘。
   ⚠ usb_uac_poll 会写 NVS（关缓存 5~20ms）：必须在这个
   LVGL 任务（内部 RAM 栈）里调用，不能放 PSRAM 栈任务。 */
static void iw_mode_tick_cb(lv_timer_t *timer)
{
    (void)timer;
    usb_uac_poll();
    inner_world_play_refresh();

    /* 控制中心拖动音量的"延迟落盘"兜底：正常由松手事件立即 flush，
       若没收到松手（手势被中断等），这里静默 500ms 后补写一次。 */
    if (s_dac_vol_pending) {
        iw_ctrl_volume_flush();
    }
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                             */
/* ------------------------------------------------------------------ */

void inner_world_ui_create(void)
{
    if (s_root != NULL) {
        return;
    }

    /* 全屏根容器（透明）：tabview 与状态栏都挂在它下面，
       这样"整体前置"只需 move_foreground(s_root)，不会打乱两者的叠放顺序。
       不透明黑底由 tabview 的内容容器提供（见 main_ui.c 的同款说明）。 */
    s_root = lv_obj_create(lv_screen_active());
    lv_obj_set_size(s_root, IW_W, IW_H);
    lv_obj_set_pos(s_root, 0, 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_root, 0, 0);
    lv_obj_set_style_radius(s_root, 0, 0);
    lv_obj_set_style_pad_all(s_root, 0, 0);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(s_root, LV_SCROLLBAR_MODE_OFF);

    /* 两页 tabview（隐藏顶部按钮条 → 纯横向滑动，类 ViewPager） */
    s_tv = lv_tabview_create(s_root);
    lv_tabview_set_tab_bar_position(s_tv, LV_DIR_TOP);
    lv_tabview_set_tab_bar_size(s_tv, 0);
    lv_obj_set_pos(s_tv, 0, 0);
    lv_obj_set_size(s_tv, IW_W, IW_H);
    lv_obj_set_style_bg_opa(s_tv, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_tv, 0, 0);
    lv_obj_add_flag(lv_tabview_get_tab_btns(s_tv), LV_OBJ_FLAG_HIDDEN);

    /* 内容容器铺不透明黑底（页面本身透明，避免同一像素被填多遍） */
    lv_obj_t *cont = lv_tabview_get_content(s_tv);
    lv_obj_set_style_bg_color(cont, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(cont, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(cont, 0, 0);
    lv_obj_set_style_pad_all(cont, 0, 0);

    iw_grid_page_create();                    /* 第 1 页：九宫格 */
    inner_world_play_page_create(s_tv);       /* 第 2 页：播放界面 */

    /* 顶部状态栏：与播放器同款（时间 / 页面名 / 电量），创建在 tabview 之后
       → 绘制在页面之上。挂屏幕层同级对象不行（会被 s_root 盖住），
       所以作为 s_root 的子对象创建。 */
    lv_obj_t *status_bar = ui_status_bar_create(s_root, IW_TITLE_GRID);

    /* 下拉控制中心（与播放器同一份实现）：状态栏下拉可展开，
       亮度/音量竖条可用；蓝牙开关与设置按钮禁用（dac_mode）。
       音量作用于 DAC 当前档位，由上面的 volume_* 回调落盘。 */
    const notif_cfg_t notif_cfg = {
        .dac_mode = true,
        .volume_get = iw_ctrl_volume_get,
        .volume_set = iw_ctrl_volume_set,
        .volume_flush = iw_ctrl_volume_flush,
    };
    notification_panel_create(status_bar, &notif_cfg);

    lv_obj_add_event_cb(s_tv, iw_tabs_changed_cb, LV_EVENT_VALUE_CHANGED, NULL);
    iw_sync_page_title();

    /* 模式轮询：播放页状态 + 延迟音量落盘 + EQ 名（500ms） */
    if (s_mode_timer == NULL) {
        s_mode_timer = lv_timer_create(iw_mode_tick_cb, 500, NULL);
    }

    ESP_LOGI(TAG, "更多功能界面已创建（两页：九宫格 / 播放页 + 状态栏）");

#if QCONF_INNER_USB_AUTOSTART
    /* 【调试】无人值守验证 USB 传歌：起来后直接进 USB 模式（等价于
       用户点「USB传歌」）。⚠ 仅调试用：进入后不能退回功能页，只能重启。 */
    ESP_LOGW(TAG, "INNER_USB_AUTOSTART: 自动进入 USB 传歌");
    iw_start_usb_msc();
#endif
}

void inner_world_ui_show(void)
{
    if (s_root == NULL) {
        return;
    }
    /* 回到第 1 页（功能页）：传歌失败时用户应该看到功能列表 */
    if (s_tv != NULL) {
        lv_tabview_set_act(s_tv, 0, LV_ANIM_OFF);
        iw_sync_page_title();
    }
    lv_obj_move_foreground(s_root);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_HIDDEN);
}
