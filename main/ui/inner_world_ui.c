#include "ui/inner_world_ui.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "core/hardware/audio/audio.h"
#include "core/hardware/display.h"
#include "core/storage/config_store.h"
#include "core/system/usb_device.h"
#include "core/system/usb_msc.h"
#include "core/system/usb_uac.h"
#include "core/ui/lvgl_port.h"
#include "core/utils/power_service.h"
#include "ui/harmonia_fonts/harmonia_fonts.h"
#include "ui/harmonia_recorder_ui.h"
#include "ui/harmonia_settings.h"
#include "ui/inner_world_play.h"
#include "ui/recorder_icon.h"
#include "ui/toast.h"

#include "esp_log.h"
#include "esp_heap_caps.h"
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
/* 布局：Harmonia 暖纸 / 夜墨（全部取当前主题色，不写死 RGB）             */
/* ------------------------------------------------------------------ */

#define IW_W  EXAMPLE_LCD_H_RES
#define IW_H  EXAMPLE_LCD_V_RES

/* USB 栈启动任务：栈必须放内部 RAM（SDMMC/TinyUSB 初始化都要内部 DMA 缓冲）。 */
#define IW_USB_TASK_STACK  (5 * 1024)
#define IW_USB_TASK_PRIO   5

#define IW_RETURN_TEXT "回到交互域"

/* 功能行编号（按下标索引到 s_cells[]）。 */
typedef enum {
    IW_CELL_UAC = 0,     /* USB声卡（UAC2） */
    IW_CELL_USB_MSC,     /* USB存储（TinyUSB MSC） */
    IW_CELL_RECORDER,    /* 录音机（只能在安全飞地内使用） */
    IW_CELL_RESTART,     /* 顶部返回交互域按钮 */
    IW_CELL_COUNT
} iw_cell_id_t;

static lv_obj_t *s_root = NULL;        /* 全屏根（两页 tabview） */
static lv_obj_t *s_tv = NULL;          /* 0=飞地功能页 1=USB声卡状态页 */
static lv_obj_t *s_grid_page = NULL;   /* 第 1 页 */

static iw_mode_t s_mode = IW_MODE_NONE;

/* 受"模式占用"影响的行（返回交互域始终可用） */
typedef struct {
    lv_obj_t *obj;
    const char *name;      /* Toast 里显示的功能名 */
    bool allow_in_mode;    /* 模式占用期间是否仍可点 */
} iw_cell_t;

static iw_cell_t s_cells[IW_CELL_COUNT];

static void iw_cell_click_cb(lv_event_t *e);

/* ---- USB存储（MSC）全屏层 ---- */
static lv_obj_t *s_usb_root = NULL;
static lv_obj_t *s_usb_state = NULL;
static lv_obj_t *s_usb_detail = NULL;
static lv_timer_t *s_usb_poll_timer = NULL;
static volatile bool s_usb_starting = false;

/* USB声卡启动中标志 */
static volatile bool s_uac_starting = false;

/* 模式轮询（500ms）：刷新 USB声卡连接状态 */
static lv_timer_t *s_mode_timer = NULL;

/* 返回交互域确认层（Harmonia 主题，懒创建） */
static lv_obj_t *s_confirm = NULL;

/* ------------------------------------------------------------------ */
/* 小工具                                                              */
/* ------------------------------------------------------------------ */

static inline lv_color_t iw_col(uint8_t role)
{
    return lv_color_hex(harmonia_theme_color(role));
}

static void iw_rect(lv_obj_t *p, int x, int y, int w, int h, uint8_t role)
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

static lv_obj_t *iw_label(lv_obj_t *p, int x, int y, int w,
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

/* 与播放设置一致的 16px→24px（+50%）变换；左右两列用各自的锚点。 */
static void iw_scale_item_label(lv_obj_t *label, bool right_anchor)
{
    if (label == NULL) {
        return;
    }
    lv_obj_set_style_transform_zoom(label, 384, 0);
    lv_obj_set_style_transform_pivot_x(label, right_anchor ? 250 : 0, 0);
    lv_obj_set_style_transform_pivot_y(label, 0, 0);
}

/* 透明热区：整行可点，但只由行上的更高层文字承载视觉。 */
static lv_obj_t *iw_hit(lv_obj_t *p, int x, int y, int w, int h)
{
    lv_obj_t *o = lv_obj_create(p);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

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
        return "USB存储";
    default:
        return "";
    }
}

/* ------------------------------------------------------------------ */
/* 返回交互域（退出飞地）                                                */
/* ------------------------------------------------------------------ */

/* 重启前的收尾：停掉正在工作的 DAC 模式 → 关 DAC。
   ⚠ 顺序不能反：USB声卡先停播放任务，否则它还在写 I2S，会打断 audio_shutdown
   的 pop-free 掉电序列；最后 audio_shutdown 关耳放/ASP/晶振/I2S。 */
static void iw_shutdown_before_switch(void)
{
    /* 录音和回放共用音频输出，先停止并等待后台任务收尾，再关闭 USB/DAC。 */
    harmonia_recorder_ui_shutdown();
    if (usb_uac_is_active()) {
        usb_uac_stop();
    }
    if (audio_is_initialized()) {
        audio_shutdown();
    }
}

/* 主题化全屏过渡页：和设置进入飞地的「系统切换」页同一套版式。 */
static void iw_show_transition_cover(const char *title, const char *subtitle,
                                     const char *step)
{
    lv_obj_t *cover = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(cover);
    lv_obj_set_pos(cover, 0, 0);
    lv_obj_set_size(cover, IW_W, IW_H);
    lv_obj_set_style_bg_color(cover, iw_col(0), 0);
    lv_obj_set_style_bg_opa(cover, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(cover, 0, 0);
    lv_obj_add_flag(cover, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(cover, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(cover);

    iw_label(cover, 24, 26, 412, "和声 / 系统切换", harmonia_font_cjk(),
             2, LV_TEXT_ALIGN_LEFT);
    iw_rect(cover, 0, 54, IW_W, 2, 2);
    iw_label(cover, 24, 94, 412, step, harmonia_font_num(), 3, LV_TEXT_ALIGN_LEFT);
    iw_label(cover, 24, 176, 412, title, harmonia_font_cjk(), 2, LV_TEXT_ALIGN_LEFT);
    iw_label(cover, 24, 210, 412, subtitle, harmonia_font_cjk(), 5, LV_TEXT_ALIGN_LEFT);
    iw_rect(cover, 24, 292, 64, 8, 3);
    iw_rect(cover, 92, 292, 340, 8, 1);
    iw_label(cover, 24, 322, 412, "播放现场已保存 / 正在重启…",
             harmonia_font_cjk(), 5, LV_TEXT_ALIGN_LEFT);
}

/* 确认后的动作：先铺一帧不透明主题引导页（复位期间 AMOLED 不清屏）→
   停 DAC → 重启。app_main 消费 RTC 请求位后会回到正常播放器分支。 */
static void iw_restart_ok_cb(void *arg)
{
    (void)arg;
    iw_show_transition_cover("正在回到交互域", "正在关闭飞地并重启播放器", "04");
    lv_refr_now(NULL);

    iw_shutdown_before_switch();

    ESP_LOGI(TAG, "返回交互域：重启（请求位已清 → 交互域分支）");
    vTaskDelay(pdMS_TO_TICKS(150));
    esp_restart();
}

static void iw_confirm_close(void)
{
    if (s_confirm != NULL) {
        lv_obj_del(s_confirm);
        s_confirm = NULL;
    }
}

static void iw_confirm_bg_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_confirm) {
        iw_confirm_close();
    }
}

static void iw_confirm_cancel_cb(lv_event_t *e)
{
    (void)e;
    iw_confirm_close();
}

static void iw_confirm_ok_cb(lv_event_t *e)
{
    (void)e;
    iw_confirm_close();
    iw_restart_ok_cb(NULL);
}

static lv_obj_t *iw_confirm_button(lv_obj_t *box, int x, int y, int w, int h,
                                   const char *text, bool primary,
                                   lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_obj_create(box);
    lv_obj_remove_style_all(btn);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, iw_col(primary ? 3u : 0u), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(btn, iw_col(2), 0);
    lv_obj_set_style_border_width(btn, primary ? 0 : 1, 0);
    lv_obj_set_style_radius(btn, 0, 0);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    /* 与交互域确认弹窗一致：16px 字体放大 15%，以按钮几何中心对齐文案。 */
    lv_obj_t *lbl = lv_label_create(btn);
    lv_obj_remove_style_all(lbl);
    lv_obj_set_style_text_font(lbl, harmonia_font_cjk(), 0);
    lv_obj_set_style_text_color(lbl, iw_col(2), 0);
    lv_label_set_text(lbl, text);
    lv_obj_center(lbl);
    lv_obj_set_style_transform_zoom(lbl, 295, 0);
    return btn;
}

void inner_world_ui_request_restart(void)
{
    if (s_confirm != NULL) {
        return;
    }
    s_confirm = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_confirm);
    lv_obj_set_pos(s_confirm, 0, 0);
    lv_obj_set_size(s_confirm, IW_W, IW_H);
    lv_obj_set_style_bg_color(s_confirm, lv_color_hex(0x000000u), 0);
    lv_obj_set_style_bg_opa(s_confirm, LV_OPA_60, 0);
    lv_obj_add_flag(s_confirm, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_confirm, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_confirm, iw_confirm_bg_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *box = lv_obj_create(s_confirm);
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, 30, 114);
    lv_obj_set_size(box, 400, 232);
    lv_obj_set_style_bg_color(box, iw_col(0), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, iw_col(2), 0);
    lv_obj_set_style_border_width(box, 2, 0);
    lv_obj_add_flag(box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = iw_label(box, 18, 12, 364, "回到交互域？",
                               harmonia_font_cjk(), 2, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_transform_zoom(title, 295, 0);
    lv_obj_set_style_transform_pivot_x(title, 0, 0);
    lv_obj_set_style_transform_pivot_y(title, 0, 0);
    iw_rect(box, 0, 43, 400, 1, 2);
    lv_obj_t *body = iw_label(box, 22, 56, 320,
                              "正在销毁飞地\n设备即将返回交互域",
                              harmonia_font_cjk(), 2, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_transform_zoom(body, 295, 0);
    lv_obj_set_style_transform_pivot_x(body, 0, 0);
    lv_obj_set_style_transform_pivot_y(body, 0, 0);

    /* 两键等宽、左右对称，文案在等高按钮内以中心缩放，严格纵向对齐。 */
    iw_confirm_button(box, 20, 168, 172, 42, "取消", false, iw_confirm_cancel_cb);
    iw_confirm_button(box, 208, 168, 172, 42, "返回交互域", true, iw_confirm_ok_cb);
}

/* ------------------------------------------------------------------ */
/* 第 1 页：Harmonia 飞地工作模式                                       */
/* ------------------------------------------------------------------ */

/* 进入独占模式后禁用其它功能行：降低整行不透明度（点击仍能收到 → 弹 Toast）。 */
static void iw_apply_mode_to_grid(void)
{
    for (int i = 0; i < IW_CELL_COUNT; i++) {
        if (s_cells[i].obj == NULL) {
            continue;
        }
        const bool dim = (s_mode != IW_MODE_NONE) && !s_cells[i].allow_in_mode;
        lv_obj_set_style_opa(s_cells[i].obj, dim ? LV_OPA_30 : LV_OPA_COVER, 0);
    }
}

/* 顶部右侧「回到交互域」按钮（文字按钮，暖纸底墨色描边）。 */
static void iw_return_button_cb(lv_event_t *e)
{
    (void)e;
    inner_world_ui_request_restart();
}

static void iw_return_button_create(lv_obj_t *parent)
{
    const int x = 288;
    const int y = 12;
    const int w = 154;
    const int h = 44;
    lv_obj_t *btn = lv_obj_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, iw_col(0), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, iw_col(1), LV_STATE_PRESSED);
    lv_obj_set_style_border_color(btn, iw_col(2), 0);
    lv_obj_set_style_border_width(btn, 2, 0);
    lv_obj_set_style_border_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 0, 0);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(btn, iw_return_button_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl = iw_label(btn, 0, 9, w, IW_RETURN_TEXT,
                             harmonia_font_cjk(), 2, LV_TEXT_ALIGN_CENTER);
    lv_obj_set_style_transform_zoom(lbl, 320, 0);
    lv_obj_set_style_transform_pivot_x(lbl, w / 2, 0);
    lv_obj_set_style_transform_pivot_y(lbl, 10, 0);

    s_cells[IW_CELL_RESTART].obj = btn;
    s_cells[IW_CELL_RESTART].name = IW_RETURN_TEXT;
    s_cells[IW_CELL_RESTART].allow_in_mode = true;
}

/* 一行工作模式：橙色符号 + 24px 墨字标题 + 16px 弱说明 + 右箭头。 */
static void iw_home_row_add(iw_cell_id_t id, int y, const char *icon,
                            const char *title, const char *desc)
{
    lv_obj_t *row = iw_hit(s_grid_page, 0, y, IW_W, 84);
    lv_obj_add_event_cb(row, iw_cell_click_cb, LV_EVENT_CLICKED,
                        (void *)(intptr_t)id);

    if (id == IW_CELL_RECORDER) {
        /* 录音机使用按最新参考图生成的橙色线稿；它与其余两行的字体符号
           视觉重量一致，但不依赖系统字体是否带录音/磁带字形。 38×34
           的图标放在前三行符号所在的同一列，并与两行文字整体垂直居中。 */
        lv_obj_t *rec_icon = lv_image_create(row);
        lv_obj_remove_style_all(rec_icon);
        lv_image_set_src(rec_icon, &recorder_icon);
        lv_obj_set_pos(rec_icon, 16, 23);
        lv_obj_remove_flag(rec_icon, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_remove_flag(rec_icon, LV_OBJ_FLAG_SCROLLABLE);
    } else {
        iw_label(row, 20, 25, 34, icon, &lv_font_montserrat_24, 3, LV_TEXT_ALIGN_LEFT);
    }
    lv_obj_t *name = iw_label(row, 62, 12, 330, title,
                              harmonia_font_cjk(), 2, LV_TEXT_ALIGN_LEFT);
    iw_scale_item_label(name, false);
    iw_label(row, 62, 46, 344, desc, harmonia_font_cjk(), 5, LV_TEXT_ALIGN_LEFT);
    iw_label(row, 408, 25, 30, ">", &lv_font_montserrat_24, 2, LV_TEXT_ALIGN_RIGHT);

    s_cells[id].obj = row;
    s_cells[id].name = title;
    s_cells[id].allow_in_mode = false;
    iw_rect(s_grid_page, 20, y + 83, IW_W - 40, 1, 1);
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

    /* ⚠ 本任务由 xTaskCreatePinnedToCore() 动态创建（栈在内部 RAM），
       必须用普通 vTaskDelete(NULL)。只有 task_psram_create_stack() 创建的
       任务才能用 task_psram_delete_self()；混用会触发 prvTaskDeleteWithCaps
       断言（表现为点进 USB声卡后立刻重启）。 */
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
/* USB存储（MSC）：独立的惰性全屏层                                     */
/* ------------------------------------------------------------------ */

/* 全屏层的「回到交互域」按钮与功能页同走一个确认流程 */
static void iw_usb_restart_cb(lv_event_t *e)
{
    (void)e;
    inner_world_ui_request_restart();
}

static void iw_usb_return_button_create(lv_obj_t *parent)
{
    const int x = 288;
    const int y = 12;
    const int w = 154;
    const int h = 44;
    lv_obj_t *btn = lv_obj_create(parent);
    lv_obj_remove_style_all(btn);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_style_bg_color(btn, iw_col(0), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, iw_col(1), LV_STATE_PRESSED);
    lv_obj_set_style_border_color(btn, iw_col(2), 0);
    lv_obj_set_style_border_width(btn, 2, 0);
    lv_obj_set_style_border_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(btn, 0, 0);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(btn, iw_usb_restart_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *lbl = iw_label(btn, 0, 9, w, IW_RETURN_TEXT,
                             harmonia_font_cjk(), 2, LV_TEXT_ALIGN_CENTER);
    lv_obj_set_style_transform_zoom(lbl, 320, 0);
    lv_obj_set_style_transform_pivot_x(lbl, w / 2, 0);
    lv_obj_set_style_transform_pivot_y(lbl, 10, 0);
}

static void iw_usb_info_row(int y, int h, const char *name, const char *value,
                            lv_obj_t **value_out)
{
    lv_obj_t *left = iw_label(s_usb_root, 20, y + (h - 30) / 2, 190,
                              name, harmonia_font_cjk(), 2, LV_TEXT_ALIGN_LEFT);
    iw_scale_item_label(left, false);
    lv_obj_t *right = iw_label(s_usb_root, 186, y + (h - 30) / 2, 250,
                               value, harmonia_font_cjk(), 2, LV_TEXT_ALIGN_RIGHT);
    iw_scale_item_label(right, true);
    iw_rect(s_usb_root, 20, y + h - 1, IW_W - 40, 1, 1);
    if (value_out != NULL) {
        *value_out = right;
    }
}

static void usb_ui_create(void)
{
    if (s_usb_root != NULL) {
        return;
    }

    s_usb_root = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(s_usb_root);
    lv_obj_set_size(s_usb_root, IW_W, IW_H);
    lv_obj_set_pos(s_usb_root, 0, 0);
    lv_obj_set_style_bg_color(s_usb_root, iw_col(0), 0);
    lv_obj_set_style_bg_opa(s_usb_root, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_usb_root, 0, 0);
    lv_obj_clear_flag(s_usb_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(s_usb_root, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(s_usb_root, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *title = iw_label(s_usb_root, 20, 7, 260, "USB存储",
                               harmonia_font_cjk(), 2, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_transform_zoom(title, 416, 0);
    lv_obj_set_style_transform_pivot_x(title, 0, 0);
    lv_obj_set_style_transform_pivot_y(title, 0, 0);
    iw_label(s_usb_root, 21, 45, 260, "USB MASS STORAGE",
             &lv_font_montserrat_14, 4, LV_TEXT_ALIGN_LEFT);
    iw_usb_return_button_create(s_usb_root);
    iw_rect(s_usb_root, 0, 78, IW_W, 2, 2);

    iw_label(s_usb_root, 20, 98, 420, "连接状态",
             harmonia_font_cjk(), 4, LV_TEXT_ALIGN_LEFT);
    s_usb_state = iw_label(s_usb_root, 20, 122, 420, "正在启动 USB…",
                           harmonia_font_cjk(), 3, LV_TEXT_ALIGN_LEFT);
    iw_scale_item_label(s_usb_state, false);
    iw_rect(s_usb_root, 20, 167, 48, 4, 3);
    iw_rect(s_usb_root, 20, 181, IW_W - 40, 1, 1);

    iw_usb_info_row(186, 54, "共享介质", "SD 卡", NULL);
    iw_usb_info_row(240, 54, "可用容量", "", &s_usb_detail);

    iw_label(s_usb_root, 20, 316, 420,
             "将存储卡连接到电脑后，可直接复制歌曲文件。\n"
             "传完请在电脑上安全弹出，再回到交互域。\n"
             "若电脑未识别，可把 USB 插头翻面重试。",
             harmonia_font_cjk(), 5, LV_TEXT_ALIGN_LEFT);

    ESP_LOGI(TAG, "USB 存储界面已创建（Harmonia 主题）");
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
        lv_obj_set_style_text_color(s_usb_state, iw_col(2), 0);
    } else {
        lv_label_set_text(s_usb_state, "等待电脑识别…");
        lv_obj_set_style_text_color(s_usb_state, iw_col(3), 0);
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

    /* 成功：禁止自动息屏（传歌通常没有触摸操作；息屏会导致超时关机）。 */
    power_service_set_hold_awake(true);

    char cap[24];
    format_capacity(usb_msc_capacity_bytes(), cap, sizeof(cap));
    if (s_usb_detail != NULL) {
        lv_label_set_text(s_usb_detail, cap);
    }
    lv_label_set_text(s_usb_state, "等待电脑识别…");
    lv_obj_set_style_text_color(s_usb_state, iw_col(3), 0);

    if (s_usb_poll_timer == NULL) {
        s_usb_poll_timer = lv_timer_create(iw_usb_poll_cb, 500, NULL);
    }
    ESP_LOGI(TAG, "USB 存储界面就绪（容量 %s）", cap);
}

/* 启动 USB 栈的任务：SD 初始化 + TinyUSB 安装都不能在 LVGL 回调里同步做 */
static void iw_usb_start_task(void *arg)
{
    (void)arg;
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
        lv_obj_set_style_text_color(s_usb_state, iw_col(3), 0);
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
        ui_toast_show("内存不足，无法启动 USB 存储");
        lv_obj_add_flag(s_usb_root, LV_OBJ_FLAG_HIDDEN);
        inner_world_ui_set_mode(IW_MODE_NONE);
        inner_world_ui_show();
    }
    ESP_LOGI(TAG, "进入 USB 存储（启动中）");
}

/* ------------------------------------------------------------------ */
/* 功能行点击（统一入口）                                                */
/* ------------------------------------------------------------------ */

static void iw_cell_click_cb(lv_event_t *e)
{
    const iw_cell_id_t id = (iw_cell_id_t)(intptr_t)lv_event_get_user_data(e);
    const iw_cell_t *cell = &s_cells[id];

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
    case IW_CELL_RECORDER:
        harmonia_recorder_ui_open();
        break;
    case IW_CELL_RESTART:
    default:
        inner_world_ui_request_restart();
        break;
    }
}

/* ------------------------------------------------------------------ */
/* 第 1 页创建                                                          */
/* ------------------------------------------------------------------ */

static void iw_grid_page_create(void)
{
    s_grid_page = lv_tabview_add_tab(s_tv, "");
    /* 保留 tabview_add_tab 设定的 100%×100% 页面尺寸，只覆盖背景/边框/内边距。 */
    lv_obj_set_style_bg_color(s_grid_page, iw_col(0), 0);
    lv_obj_set_style_bg_opa(s_grid_page, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_grid_page, 0, 0);
    lv_obj_set_style_radius(s_grid_page, 0, 0);
    lv_obj_set_style_pad_all(s_grid_page, 0, 0);
    lv_obj_clear_flag(s_grid_page, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(s_grid_page, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *title = iw_label(s_grid_page, 20, 7, 260, "安全飞地",
                               harmonia_font_cjk(), 2, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_transform_zoom(title, 416, 0);
    lv_obj_set_style_transform_pivot_x(title, 0, 0);
    lv_obj_set_style_transform_pivot_y(title, 0, 0);
    iw_label(s_grid_page, 21, 45, 260, "ENCLAVE",
             &lv_font_montserrat_14, 4, LV_TEXT_ALIGN_LEFT);
    iw_return_button_create(s_grid_page);
    iw_rect(s_grid_page, 0, 78, IW_W, 2, 2);

    iw_label(s_grid_page, 20, 88, 420, "独占工作模式 / EXCLUSIVE MODES",
             harmonia_font_cjk(), 4, LV_TEXT_ALIGN_LEFT);

    /* 两个工作模式：与播放设置的黑色大字行、细分隔线保持同一语言。 */
    iw_home_row_add(IW_CELL_UAC, 118, LV_SYMBOL_AUDIO, "USB声卡",
                    "将本机作为电脑的外置 USB 声卡播放音乐");
    iw_home_row_add(IW_CELL_USB_MSC, 202, LV_SYMBOL_USB, "USB存储",
                    "把存储卡作为 U 盘连接电脑，传输歌曲文件");
    iw_home_row_add(IW_CELL_RECORDER, 286, NULL, "录音机",
                    "录制语音备忘，支持暂停、回放与管理列表");

    iw_label(s_grid_page, 20, 378, 420,
             "进入工作模式后，需重启才能切换。\n"
             "退出飞地将保存播放进度，并返回日常播放器。\n"
             "低电保护与充电状态由电源管理统一处理。",
             harmonia_font_cjk(), 5, LV_TEXT_ALIGN_LEFT);
}

/* ------------------------------------------------------------------ */
/* 模式 / 页面切换                                                      */
/* ------------------------------------------------------------------ */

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
        lv_tabview_set_act(s_tv, 1, LV_ANIM_ON);
    } else if (mode == IW_MODE_NONE) {
        lv_tabview_set_act(s_tv, 0, LV_ANIM_OFF);
    }
    ESP_LOGI(TAG, "mode -> %s", iw_mode_name(mode)[0] != '\0'
                                     ? iw_mode_name(mode) : "none");
}

/* 500ms 模式轮询：刷新 USB声卡连接状态。usb_uac_poll 会写 NVS（关缓存），
   必须留在 LVGL 任务里调用。 */
static void iw_mode_tick_cb(lv_timer_t *timer)
{
    (void)timer;
    usb_uac_poll();
    inner_world_play_refresh();
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                             */
/* ------------------------------------------------------------------ */

void inner_world_ui_create(void)
{
    if (s_root != NULL) {
        return;
    }

    /* 主题表在 harmonia_settings 模块里；飞地启动路径不创建设置页，先同步一次。 */
    harmonia_theme_reload();

    s_root = lv_obj_create(lv_screen_active());
    lv_obj_set_size(s_root, IW_W, IW_H);
    lv_obj_set_pos(s_root, 0, 0);
    lv_obj_set_style_bg_opa(s_root, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_root, 0, 0);
    lv_obj_set_style_radius(s_root, 0, 0);
    lv_obj_set_style_pad_all(s_root, 0, 0);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(s_root, LV_SCROLLBAR_MODE_OFF);

    s_tv = lv_tabview_create(s_root);
    lv_tabview_set_tab_bar_position(s_tv, LV_DIR_TOP);
    lv_tabview_set_tab_bar_size(s_tv, 0);
    lv_obj_set_pos(s_tv, 0, 0);
    lv_obj_set_size(s_tv, IW_W, IW_H);
    lv_obj_set_style_bg_opa(s_tv, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_tv, 0, 0);
    lv_obj_add_flag(lv_tabview_get_tab_btns(s_tv), LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *cont = lv_tabview_get_content(s_tv);
    lv_obj_set_style_bg_color(cont, iw_col(0), 0);
    lv_obj_set_style_bg_opa(cont, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(cont, 0, 0);
    lv_obj_set_style_pad_all(cont, 0, 0);

    iw_grid_page_create();                    /* 第 1 页：工作模式 */
    inner_world_play_page_create(s_tv);       /* 第 2 页：USB声卡状态 */

    s_mode = IW_MODE_NONE;
    iw_apply_mode_to_grid();

    if (s_mode_timer == NULL) {
        s_mode_timer = lv_timer_create(iw_mode_tick_cb, 500, NULL);
    }

    ESP_LOGI(TAG, "安全飞地界面已创建（Harmonia 主题：工作模式 / USB声卡）");

#if QCONF_INNER_USB_AUTOSTART
    ESP_LOGW(TAG, "INNER_USB_AUTOSTART: 自动进入 USB 存储");
    iw_start_usb_msc();
#endif
}

void inner_world_ui_show(void)
{
    if (s_root == NULL) {
        return;
    }
    if (s_tv != NULL) {
        lv_tabview_set_act(s_tv, 0, LV_ANIM_OFF);
    }
    lv_obj_move_foreground(s_root);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_HIDDEN);
}
