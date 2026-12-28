#include "ui/wifi_transfer_ui.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "core/ui/lvgl_port.h"
#include "core/utils/power_service.h"
#include "harmonia_wifi_transfer.h"
#include "ui/harmonia_fonts/harmonia_fonts.h"
#include "ui/harmonia_settings.h"
#include "ui/inner_world_ui.h"
#include "ui/toast.h"

#include "esp_err.h"
#include "esp_log.h"

static const char *TAG = "wifi_transfer_ui";

#define WIFI_UI_W 460
#define WIFI_UI_H 460
#define WIFI_UI_WORK_STACK 12288
#define WIFI_UI_WORK_PRIO 5
#define WIFI_UI_QR_SIZE 204
#define WIFI_UI_QR_BOX_SIZE 214

typedef enum {
    WIFI_UI_IDLE = 0,
    WIFI_UI_STARTING,
    WIFI_UI_READY,
    WIFI_UI_FAILED,
    WIFI_UI_STOPPING,
    WIFI_UI_STOPPED,
} wifi_ui_state_t;

static lv_obj_t *s_root;
static lv_obj_t *s_qr;
static lv_obj_t *s_lbl_step;
static lv_obj_t *s_lbl_hint;
static lv_obj_t *s_lbl_status;
static lv_obj_t *s_btn_wifi;
static lv_obj_t *s_btn_url;
static lv_obj_t *s_lbl_tab_wifi;
static lv_obj_t *s_lbl_tab_url;
static lv_obj_t *s_progress;
static lv_obj_t *s_progress_fill;
static lv_timer_t *s_timer;

static bool s_built;
static bool s_visible;
static bool s_tab_url;
static bool s_hold_awake;

static volatile wifi_ui_state_t s_state = WIFI_UI_IDLE;
static volatile bool s_worker_busy;
static volatile esp_err_t s_last_err = ESP_OK;

static uint32_t s_seen_success;
static uint32_t s_seen_failure;
static uint32_t s_last_progress_pct = UINT32_MAX;
static bool s_fail_toast_shown;

static void wifi_ui_timer_cb(lv_timer_t *timer);
static void wifi_ui_worker_task(void *arg);

static inline lv_color_t wifi_ui_col(uint8_t role)
{
    return lv_color_hex(harmonia_theme_color(role));
}

static lv_obj_t *wifi_ui_rect(lv_obj_t *parent, int x, int y, int w, int h,
                              uint8_t role)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, wifi_ui_col(role), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *wifi_ui_label(lv_obj_t *parent, int x, int y, int w,
                               const char *text, const lv_font_t *font,
                               uint8_t role, lv_text_align_t align)
{
    lv_obj_t *o = lv_label_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_width(o, w);
    lv_obj_set_height(o, LV_SIZE_CONTENT);
    lv_obj_set_style_text_font(o, font, 0);
    lv_obj_set_style_text_color(o, wifi_ui_col(role), 0);
    lv_obj_set_style_text_align(o, align, 0);
    lv_obj_set_style_text_line_space(o, 1, 0);
    lv_label_set_long_mode(o, LV_LABEL_LONG_WRAP);
    lv_label_set_text(o, text != NULL ? text : "");
    return o;
}

static void wifi_ui_set_text(lv_obj_t *label, const char *text)
{
    if (label == NULL || text == NULL) {
        return;
    }
    const char *cur = lv_label_get_text(label);
    if (cur != NULL && strcmp(cur, text) == 0) {
        return;
    }
    lv_label_set_text(label, text);
}

static void wifi_ui_set_status(const char *text, uint8_t role)
{
    wifi_ui_set_text(s_lbl_status, text);
    lv_obj_set_style_text_color(s_lbl_status, wifi_ui_col(role), 0);
}

static void wifi_ui_set_progress_visible(bool visible)
{
    if (visible) {
        lv_obj_remove_flag(s_progress, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_progress, LV_OBJ_FLAG_HIDDEN);
    }
}

/* 两个二维码入口：热点码用于手机一键连接；网页码用于连上热点后打开传歌页。 */
static void wifi_ui_update_tab_ui(void)
{
    if (!s_built) {
        return;
    }
    const char *step;
    const char *hint;
    if (!s_tab_url) {
        step = "STEP 1 / 扫码连接热点";
        hint = "热点 Harmonia-HiFi   密码 12345678";
        lv_qrcode_set_data(s_qr,
                           "WIFI:T:WPA;S:" HARMONIA_WIFI_TRANSFER_SSID
                           ";P:" HARMONIA_WIFI_TRANSFER_PASSWORD ";;");
    } else {
        step = "STEP 2 / 扫码打开传歌网页";
        hint = "浏览器访问：" HARMONIA_WIFI_TRANSFER_URL;
        lv_qrcode_set_data(s_qr, HARMONIA_WIFI_TRANSFER_URL);
    }
    wifi_ui_set_text(s_lbl_step, step);
    wifi_ui_set_text(s_lbl_hint, hint);

    lv_obj_set_style_bg_color(s_btn_wifi, wifi_ui_col(s_tab_url ? 0 : 3), 0);
    lv_obj_set_style_bg_color(s_btn_wifi, wifi_ui_col(s_tab_url ? 1 : 3), LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(s_btn_url, wifi_ui_col(s_tab_url ? 3 : 0), 0);
    lv_obj_set_style_bg_color(s_btn_url, wifi_ui_col(s_tab_url ? 3 : 1), LV_STATE_PRESSED);
    lv_obj_set_style_text_color(s_lbl_tab_wifi,
                                s_tab_url ? wifi_ui_col(2) : lv_color_white(), 0);
    lv_obj_set_style_text_color(s_lbl_tab_url,
                                s_tab_url ? lv_color_white() : wifi_ui_col(2), 0);
}

static void wifi_ui_tab_wifi_cb(lv_event_t *e)
{
    (void)e;
    s_tab_url = false;
    wifi_ui_update_tab_ui();
}

static void wifi_ui_tab_url_cb(lv_event_t *e)
{
    (void)e;
    s_tab_url = true;
    wifi_ui_update_tab_ui();
}

static lv_obj_t *wifi_ui_make_tab(lv_obj_t *parent, int x, const char *text,
                                  lv_event_cb_t cb, lv_obj_t **label_out)
{
    lv_obj_t *btn = wifi_ui_rect(parent, x, 400, 198, 44, 0);
    lv_obj_set_style_border_color(btn, wifi_ui_col(2), 0);
    lv_obj_set_style_border_width(btn, 2, 0);
    lv_obj_set_style_border_opa(btn, LV_OPA_COVER, 0);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *label = wifi_ui_label(btn, 0, 9, 198, text,
                                    harmonia_font_cjk(), 2, LV_TEXT_ALIGN_CENTER);
    lv_obj_set_style_transform_zoom(label, 300, 0);
    lv_obj_set_style_transform_pivot_x(label, 99, 0);
    lv_obj_set_style_transform_pivot_y(label, 10, 0);
    *label_out = label;
    return btn;
}

static void wifi_ui_build_once(void)
{
    if (s_built) {
        return;
    }

    s_root = wifi_ui_rect(lv_screen_active(), 0, 0, WIFI_UI_W, WIFI_UI_H, 0);
    /* 全屏可点，拦住底层飞地九宫格的触摸事件。 */
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *title = wifi_ui_label(s_root, 20, 7, 260, "Wi-Fi 传歌",
                                    harmonia_font_cjk(), 2, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_transform_zoom(title, 416, 0);
    lv_obj_set_style_transform_pivot_x(title, 0, 0);
    lv_obj_set_style_transform_pivot_y(title, 0, 0);
    wifi_ui_label(s_root, 21, 45, 260, "WI-FI TRANSFER",
                  &lv_font_montserrat_14, 4, LV_TEXT_ALIGN_LEFT);
    /* 与飞地首页、USB存储、录音机共用同一个返回交互域按钮（含确认弹窗）。 */
    (void)inner_world_ui_return_button_create(s_root);
    wifi_ui_rect(s_root, 0, 78, WIFI_UI_W, 2, 2);

    /* 二维码始终用白底高对比黑码，不跟随夜墨主题反色，保证识别率。 */
    lv_obj_t *qr_box = lv_obj_create(s_root);
    lv_obj_remove_style_all(qr_box);
    lv_obj_set_pos(qr_box, (WIFI_UI_W - WIFI_UI_QR_BOX_SIZE) / 2, 88);
    lv_obj_set_size(qr_box, WIFI_UI_QR_BOX_SIZE, WIFI_UI_QR_BOX_SIZE);
    lv_obj_set_style_bg_color(qr_box, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(qr_box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(qr_box, lv_color_hex(0x121212), 0);
    lv_obj_set_style_border_width(qr_box, 2, 0);
    lv_obj_set_style_border_opa(qr_box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(qr_box, 0, 0);
    lv_obj_remove_flag(qr_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(qr_box, LV_OBJ_FLAG_CLICKABLE);

    s_qr = lv_qrcode_create(qr_box);
    lv_qrcode_set_size(s_qr, WIFI_UI_QR_SIZE);
    lv_qrcode_set_dark_color(s_qr, lv_color_hex(0x121212));
    lv_qrcode_set_light_color(s_qr, lv_color_white());
    lv_qrcode_set_quiet_zone(s_qr, true);
    lv_obj_set_pos(s_qr, (WIFI_UI_QR_BOX_SIZE - WIFI_UI_QR_SIZE) / 2,
                   (WIFI_UI_QR_BOX_SIZE - WIFI_UI_QR_SIZE) / 2);

    s_lbl_step = wifi_ui_label(s_root, 20, 309, 420, "",
                               harmonia_font_cjk(), 3, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_transform_zoom(s_lbl_step, 295, 0);
    lv_obj_set_style_transform_pivot_x(s_lbl_step, 0, 0);
    lv_obj_set_style_transform_pivot_y(s_lbl_step, 0, 0);

    s_lbl_hint = wifi_ui_label(s_root, 20, 330, 420, "",
                               harmonia_font_cjk(), 2, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_transform_zoom(s_lbl_hint, 295, 0);
    lv_obj_set_style_transform_pivot_x(s_lbl_hint, 0, 0);
    lv_obj_set_style_transform_pivot_y(s_lbl_hint, 0, 0);

    s_lbl_status = wifi_ui_label(s_root, 20, 351, 420, "",
                                 harmonia_font_cjk(), 5, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_transform_zoom(s_lbl_status, 295, 0);
    lv_obj_set_style_transform_pivot_x(s_lbl_status, 0, 0);
    lv_obj_set_style_transform_pivot_y(s_lbl_status, 0, 0);

    /* 上传进度条：空闲时隐藏；上传时以橙色填充显示百分比。 */
    s_progress = wifi_ui_rect(s_root, 20, 379, 420, 8, 1);
    s_progress_fill = wifi_ui_rect(s_progress, 0, 0, 0, 8, 3);

    s_btn_wifi = wifi_ui_make_tab(s_root, 24, "1. 连热点码",
                                   wifi_ui_tab_wifi_cb, &s_lbl_tab_wifi);
    s_btn_url = wifi_ui_make_tab(s_root, 238, "2. 传歌网址码",
                                  wifi_ui_tab_url_cb, &s_lbl_tab_url);

    s_timer = lv_timer_create(wifi_ui_timer_cb, 100, NULL);
    s_built = true;
    s_tab_url = false;
    wifi_ui_update_tab_ui();
    wifi_ui_set_status("准备启动无线热点…", 5);
    wifi_ui_set_progress_visible(false);
    ESP_LOGI(TAG, "Wi-Fi 传歌界面已创建（Harmonia 主题）");
}

/*
 * Wi-Fi 初始化会等待射频/网络栈就绪，不能放在 LVGL 任务里同步执行。
 * 启停期间界面仍可刷新，结果通过 s_state 交回 LVGL 任务处理。
 */
static bool wifi_ui_spawn_worker(void)
{
    if (s_worker_busy) {
        return false;
    }
    s_worker_busy = true;
    s_last_err = ESP_OK;
    TaskHandle_t handle = NULL;
    // Wi-Fi 初始化会进入 NVS，并在某些阶段临时关闭 Flash cache；
    // 此时任务栈必须位于内部 RAM，不能使用 PSRAM 栈。
    BaseType_t ok = xTaskCreatePinnedToCore(wifi_ui_worker_task,
                                            "wifi_transfer_ui",
                                            WIFI_UI_WORK_STACK,
                                            NULL,
                                            WIFI_UI_WORK_PRIO,
                                            &handle,
                                            tskNO_AFFINITY);
    if (ok != pdPASS) {
        s_worker_busy = false;
        s_last_err = ESP_ERR_NO_MEM;
        ESP_LOGE(TAG, "create Wi-Fi worker task failed");
        return false;
    }
    return true;
}

static void wifi_ui_worker_task(void *arg)
{
    (void)arg;
    esp_err_t err = harmonia_wifi_transfer_start("/sdcard",
                                                 HARMONIA_WIFI_TRANSFER_SSID,
                                                 HARMONIA_WIFI_TRANSFER_PASSWORD);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "SoftAP ready: %s / %s",
                 HARMONIA_WIFI_TRANSFER_SSID, HARMONIA_WIFI_TRANSFER_URL);
    } else {
        ESP_LOGE(TAG, "SoftAP start failed: %s", esp_err_to_name(err));
    }
    s_last_err = err;
    s_state = (err == ESP_OK) ? WIFI_UI_READY : WIFI_UI_FAILED;
    s_worker_busy = false;
    vTaskDelete(NULL);
}

static void wifi_ui_show_upload_events(void)
{
    uint32_t success = 0;
    uint32_t failure = 0;
    harmonia_wifi_transfer_get_upload_events(&success, &failure);
    if (success != s_seen_success) {
        s_seen_success = success;
        ui_toast_show("上传成功，文件已保存到存储卡");
    }
    if (failure != s_seen_failure) {
        s_seen_failure = failure;
        ui_toast_show("上传失败，请重新上传");
    }
}

static void wifi_ui_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_built || !s_visible) {
        return;
    }

    if (s_state == WIFI_UI_STARTING) {
        wifi_ui_set_status("正在启动无线热点…", 3);
        return;
    }

    if (s_state == WIFI_UI_FAILED) {
        wifi_ui_set_status("热点启动失败，请返回后重试", 3);
        if (!s_fail_toast_shown) {
            s_fail_toast_shown = true;
            ui_toast_show("Wi-Fi 热点启动失败");
        }
        return;
    }

    if (s_state != WIFI_UI_READY) {
        return;
    }

    wifi_ui_show_upload_events();

    char status[96];
    if (harmonia_wifi_transfer_is_uploading()) {
        uint32_t received = 0;
        uint32_t total = 0;
        harmonia_wifi_transfer_get_upload_progress(&received, &total);
        uint32_t pct = 0;
        if (total > 0) {
            pct = (uint32_t)(((uint64_t)received * 100U) / total);
            if (pct > 100U) {
                pct = 100U;
            }
        }
        if (pct != s_last_progress_pct) {
            s_last_progress_pct = pct;
            lv_obj_set_width(s_progress_fill, (int32_t)((420U * pct) / 100U));
        }
        wifi_ui_set_progress_visible(true);
        snprintf(status, sizeof(status),
                 "正在接收文件 %lu%%（%lu / %lu KB）",
                 (unsigned long)pct,
                 (unsigned long)((received + 512U) / 1024U),
                 (unsigned long)((total + 512U) / 1024U));
        wifi_ui_set_status(status, 3);
        return;
    }

    if (s_last_progress_pct != UINT32_MAX) {
        s_last_progress_pct = UINT32_MAX;
        lv_obj_set_width(s_progress_fill, 0);
    }
    wifi_ui_set_progress_visible(false);

    int clients = harmonia_wifi_transfer_client_count();
    if (clients > 0) {
        snprintf(status, sizeof(status),
                 "已连接 %d 台设备，文件将保存到 SD 卡根目录", clients);
        wifi_ui_set_status(status, 2);
    } else {
        wifi_ui_set_status("热点已开启，等待手机连接", 5);
    }
}

void harmonia_wifi_transfer_ui_open(void)
{
    if (s_worker_busy) {
        ESP_LOGW(TAG, "Wi-Fi worker is still busy");
        return;
    }

    wifi_ui_build_once();
    s_seen_success = 0;
    s_seen_failure = 0;
    s_last_progress_pct = UINT32_MAX;
    s_fail_toast_shown = false;
    s_tab_url = false;
    wifi_ui_update_tab_ui();
    wifi_ui_set_status("正在启动无线热点…", 3);
    wifi_ui_set_progress_visible(false);
    lv_obj_set_width(s_progress_fill, 0);

    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_root);
    s_visible = true;
    lv_timer_resume(s_timer);
    if (!s_hold_awake) {
        power_service_set_hold_awake(true);
        s_hold_awake = true;
    }

    /*
     * 必须先置 STARTING 再创建工作线程：双核上 worker 可能很快返回，
     * 晚写状态会把 READY / FAILED 覆盖回 STARTING。
     */
    s_state = WIFI_UI_STARTING;
    if (!wifi_ui_spawn_worker()) {
        s_state = WIFI_UI_FAILED;
        s_last_err = ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "Wi-Fi 传歌页面已打开");
}

void harmonia_wifi_transfer_ui_shutdown(void)
{
    if (!s_built) {
        return;
    }

    /* 等待启动任务退出，避免在 Wi-Fi 初始化中途释放驱动造成竞争。 */
    TickType_t start = xTaskGetTickCount();
    while (s_worker_busy &&
           (xTaskGetTickCount() - start) < pdMS_TO_TICKS(15000)) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (s_worker_busy) {
        ESP_LOGW(TAG, "Wi-Fi worker did not finish in time; forcing stop");
    }
    esp_err_t err = harmonia_wifi_transfer_stop();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi stop: %s", esp_err_to_name(err));
    }

    s_state = WIFI_UI_IDLE;
    s_visible = false;
    if (s_timer != NULL) {
        lv_timer_pause(s_timer);
    }
    if (s_root != NULL) {
        lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_hold_awake) {
        power_service_set_hold_awake(false);
        s_hold_awake = false;
    }
    ESP_LOGI(TAG, "Wi-Fi 传歌页面已关闭");
}
