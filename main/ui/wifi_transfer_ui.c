#include "ui/wifi_transfer_ui.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "core/hardware/battery.h"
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
static lv_obj_t *s_lbl_url;
static lv_obj_t *s_lbl_status;
static lv_obj_t *s_lbl_batt;
static lv_obj_t *s_progress;
static lv_obj_t *s_progress_fill;
static lv_timer_t *s_timer;

static bool s_built;
static bool s_visible;
static bool s_hold_awake;

static volatile wifi_ui_state_t s_state = WIFI_UI_IDLE;
static volatile bool s_worker_busy;
static volatile esp_err_t s_last_err = ESP_OK;

static uint32_t s_seen_success;
static uint32_t s_seen_failure;
static uint32_t s_last_progress_pct = UINT32_MAX;
static bool s_fail_toast_shown;

/* 本地WiFi模式：复用同一页面，但不启动 SoftAP，只开网页服务（STA 在线）。 */
static bool s_local_mode;
static char s_local_ssid[33];
static char s_local_ip[20];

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

/* 文案随模式切换：热点模式显示热点信息与连接码，本地模式显示 STA 地址。 */
static void wifi_ui_update_texts(void)
{
    if (s_local_mode) {
        char buf[96];
        wifi_ui_set_text(s_lbl_step, "扫码打开传歌网页");
        snprintf(buf, sizeof(buf), "已连接 “%s” · 手机需在同一网络",
                 s_local_ssid);
        wifi_ui_set_text(s_lbl_hint, buf);
        snprintf(buf, sizeof(buf), "浏览器访问 http://%s", s_local_ip);
        wifi_ui_set_text(s_lbl_url, buf);
        snprintf(buf, sizeof(buf), "http://%s/", s_local_ip);
        lv_qrcode_set_data(s_qr, buf);
        return;
    }
    wifi_ui_set_text(s_lbl_step, "扫码连接热点");
    wifi_ui_set_text(s_lbl_hint, "热点 " HARMONIA_WIFI_TRANSFER_SSID
                                 " · 密码 " HARMONIA_WIFI_TRANSFER_PASSWORD);
    wifi_ui_set_text(s_lbl_url, "浏览器访问 " HARMONIA_WIFI_TRANSFER_URL);
    lv_qrcode_set_data(s_qr,
                       "WIFI:T:WPA;S:" HARMONIA_WIFI_TRANSFER_SSID
                       ";P:" HARMONIA_WIFI_TRANSFER_PASSWORD ";;");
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
    lv_obj_set_pos(qr_box, (WIFI_UI_W - WIFI_UI_QR_BOX_SIZE) / 2, 106);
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
    /* 只有一个二维码：Wi-Fi 热点连接码。 */
    lv_qrcode_set_data(s_qr,
                       "WIFI:T:WPA;S:" HARMONIA_WIFI_TRANSFER_SSID
                       ";P:" HARMONIA_WIFI_TRANSFER_PASSWORD ";;");

    /* 引导语放在二维码上方居中，不遮挡二维码。 */
    s_lbl_step = wifi_ui_label(s_root, 0, 82, 460, "",
                               harmonia_font_cjk(), 3, LV_TEXT_ALIGN_CENTER);
    lv_obj_set_style_transform_zoom(s_lbl_step, 295, 0);
    lv_obj_set_style_transform_pivot_x(s_lbl_step, 230, 0);
    lv_obj_set_style_transform_pivot_y(s_lbl_step, 0, 0);

    /* 说明信息（热点/地址）统一用全字库 24px：再放大 15%（zoom 230），
       并整体向下扩展，行间与状态行之间留出间距，互不遮挡。 */
    s_lbl_hint = wifi_ui_label(s_root, 20, 326, 420, "",
                               harmonia_font_content(), 2, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_transform_zoom(s_lbl_hint, 230, 0);
    lv_obj_set_style_transform_pivot_x(s_lbl_hint, 0, 0);
    lv_obj_set_style_transform_pivot_y(s_lbl_hint, 0, 0);

    s_lbl_url = wifi_ui_label(s_root, 20, 380, 420, "",
                              harmonia_font_content(), 2, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_transform_zoom(s_lbl_url, 230, 0);
    lv_obj_set_style_transform_pivot_x(s_lbl_url, 0, 0);
    lv_obj_set_style_transform_pivot_y(s_lbl_url, 0, 0);

    s_lbl_status = wifi_ui_label(s_root, 20, 408, 420, "",
                                 harmonia_font_cjk(), 5, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_transform_zoom(s_lbl_status, 250, 0);
    lv_obj_set_style_transform_pivot_x(s_lbl_status, 0, 0);
    lv_obj_set_style_transform_pivot_y(s_lbl_status, 0, 0);

    /* 上传进度条：空闲时隐藏；上传时以橙色填充显示百分比。 */
    s_progress = wifi_ui_rect(s_root, 20, 433, 420, 8, 1);
    s_progress_fill = wifi_ui_rect(s_progress, 0, 0, 0, 8, 3);

    /* 设备电量：纯文字靠屏幕右边缘，与“扫码连接热点”同行，位于二维码右上角。 */
    s_lbl_batt = wifi_ui_label(s_root, 290, 82, 158, "电量 --%",
                               harmonia_font_cjk(), 2, LV_TEXT_ALIGN_RIGHT);
    lv_obj_set_style_transform_zoom(s_lbl_batt, 300, 0);
    lv_obj_set_style_transform_pivot_x(s_lbl_batt, 158, 0);
    lv_obj_set_style_transform_pivot_y(s_lbl_batt, 0, 0);

    s_timer = lv_timer_create(wifi_ui_timer_cb, 100, NULL);
    s_built = true;
    wifi_ui_update_texts();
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
    esp_err_t err;
    if (s_local_mode) {
        err = harmonia_wifi_transfer_start_server_only("/sdcard");
    } else {
        err = harmonia_wifi_transfer_start("/sdcard",
                                           HARMONIA_WIFI_TRANSFER_SSID,
                                           HARMONIA_WIFI_TRANSFER_PASSWORD);
    }
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "transfer service ready (local=%d)", (int)s_local_mode);
    } else {
        ESP_LOGE(TAG, "transfer service start failed: %s",
                 esp_err_to_name(err));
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
        wifi_ui_set_status(s_local_mode ? "正在启动传歌服务…"
                                        : "正在启动无线热点…", 3);
        return;
    }

    if (s_state == WIFI_UI_FAILED) {
        wifi_ui_set_status(s_local_mode ? "服务启动失败，请返回后重试"
                                        : "热点启动失败，请返回后重试", 3);
        if (!s_fail_toast_shown) {
            s_fail_toast_shown = true;
            ui_toast_show(s_local_mode ? "Web传歌服务启动失败"
                                       : "Wi-Fi 热点启动失败");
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

    if (s_local_mode) {
        /* 本地模式：STA 在线，无法统计热点客户端，提示同网段访问。 */
        wifi_ui_set_status("服务已开启，网页中可切换目录并传歌", 2);
    } else {
        int clients = harmonia_wifi_transfer_client_count();
        if (clients > 0) {
            snprintf(status, sizeof(status),
                     "已连接 %d 台设备，网页中可切换目录并传歌", clients);
            wifi_ui_set_status(status, 2);
        } else {
            wifi_ui_set_status("热点已开启，等待手机连接", 5);
        }
    }

    /* 右上角电量随电池快照刷新。 */
    battery_info_t binfo;
    char batt[24];
    if (battery_read_info(&binfo) == ESP_OK && binfo.available &&
        binfo.percent != 0xFFu) {
        snprintf(batt, sizeof(batt), "电量 %u%%", (unsigned)binfo.percent);
    } else {
        snprintf(batt, sizeof(batt), "电量 --%%");
    }
    wifi_ui_set_text(s_lbl_batt, batt);
}

static void wifi_ui_open_common(void)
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
    wifi_ui_update_texts();
    wifi_ui_set_status(s_local_mode ? "正在启动传歌服务…"
                                    : "正在启动无线热点…", 3);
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
    ESP_LOGI(TAG, "Wi-Fi 传歌页面已打开（local=%d）", (int)s_local_mode);
}

void harmonia_wifi_transfer_ui_open(void)
{
    s_local_mode = false;
    s_local_ssid[0] = '\0';
    s_local_ip[0] = '\0';
    wifi_ui_open_common();
}

void harmonia_wifi_transfer_ui_open_local(const char *ssid, const char *ip)
{
    s_local_mode = true;
    strlcpy(s_local_ssid, ssid != NULL ? ssid : "", sizeof(s_local_ssid));
    strlcpy(s_local_ip, ip != NULL ? ip : "", sizeof(s_local_ip));
    wifi_ui_open_common();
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
    esp_err_t err;
    if (s_local_mode) {
        /* 只关网页服务，STA 连接保持不动（由 harmonia_local_wifi 管理）。 */
        err = harmonia_wifi_transfer_stop_server_only();
    } else {
        err = harmonia_wifi_transfer_stop();
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi stop: %s", esp_err_to_name(err));
    }

    s_state = WIFI_UI_IDLE;
    s_local_mode = false;
    s_local_ssid[0] = '\0';
    s_local_ip[0] = '\0';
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
