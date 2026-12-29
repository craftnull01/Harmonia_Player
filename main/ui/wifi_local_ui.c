#include "ui/wifi_local_ui.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "core/utils/power_service.h"
#include "harmonia_local_wifi.h"
#include "harmonia_wifi_transfer.h"
#include "ui/harmonia_fonts/harmonia_fonts.h"
#include "ui/harmonia_settings.h"
#include "ui/inner_world_ui.h"
#include "ui/toast.h"
#include "ui/wifi_transfer_ui.h"

#include "esp_err.h"
#include "esp_log.h"

static const char *TAG = "wifi_local_ui";

#define LW_W 460
#define LW_H 460
#define LW_WORK_STACK 12288
#define LW_WORK_PRIO 5
#define LW_CONNECT_TIMEOUT_MS 45000

typedef enum {
    LW_IDLE = 0,
    LW_CONNECTING,
    LW_CONNECTED,
    LW_FAILED,
} lw_conn_state_t;

static lv_obj_t *s_root;
static lv_obj_t *s_lbl_status;
static lv_obj_t *s_pop;          /* 多 Wi-Fi 选择弹窗（NULL=未打开） */
static lv_timer_t *s_timer;

static bool s_built;
static bool s_visible;
static bool s_hold_awake;

static harmonia_lw_net_t s_nets[HARMONIA_LW_NET_MAX];
static int s_net_count;

static volatile lw_conn_state_t s_conn_state = LW_IDLE;
static volatile bool s_worker_busy;
static volatile bool s_web_ok;   /* 连接成功后网页传歌是否已自动开启 */
static char s_conn_ssid[33];
static char s_conn_ip[20];
static char s_conn_reason[48];

static void lw_timer_cb(lv_timer_t *timer);
static void lw_worker_task(void *arg);

static inline lv_color_t lw_col(uint8_t role)
{
    return lv_color_hex(harmonia_theme_color(role));
}

static lv_obj_t *lw_rect(lv_obj_t *parent, int x, int y, int w, int h,
                         uint8_t role)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lw_col(role), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

static lv_obj_t *lw_label(lv_obj_t *parent, int x, int y, int w,
                          const char *text, const lv_font_t *font,
                          uint8_t role, lv_text_align_t align)
{
    lv_obj_t *o = lv_label_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_width(o, w);
    lv_obj_set_height(o, LV_SIZE_CONTENT);
    lv_obj_set_style_text_font(o, font, 0);
    lv_obj_set_style_text_color(o, lw_col(role), 0);
    lv_obj_set_style_text_align(o, align, 0);
    lv_obj_set_style_text_line_space(o, 1, 0);
    lv_label_set_long_mode(o, LV_LABEL_LONG_WRAP);
    lv_label_set_text(o, text != NULL ? text : "");
    return o;
}

static void lw_set_text(lv_obj_t *label, const char *text)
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

static lv_obj_t *lw_hit(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_set_style_radius(o, 0, 0);
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    return o;
}

/* 与飞地主页功能行一致的行样式：橙色符号 + 24px 标题 + 16px 弱说明 + 右箭头。 */
static void lw_row_add(lv_obj_t *parent, int y, const char *icon,
                       const char *title, const char *desc,
                       lv_event_cb_t cb, intptr_t id)
{
    lv_obj_t *row = lw_hit(parent, 0, y, LW_W, 70);
    lv_obj_add_event_cb(row, cb, LV_EVENT_CLICKED, (void *)id);

    lw_label(row, 20, 23, 34, icon,
             &lv_font_montserrat_24, 3, LV_TEXT_ALIGN_LEFT);

    lv_obj_t *name = lw_label(row, 62, 10, 330, title,
                              harmonia_font_cjk(), 2, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_transform_zoom(name, 384, 0);
    lv_obj_set_style_transform_pivot_x(name, 0, 0);
    lv_obj_set_style_transform_pivot_y(name, 0, 0);
    lw_label(row, 62, 44, 344, desc, harmonia_font_cjk(), 5, LV_TEXT_ALIGN_LEFT);
    lw_label(row, 408, 23, 30, ">", &lv_font_montserrat_24, 2,
             LV_TEXT_ALIGN_RIGHT);

    lw_rect(parent, 20, y + 70 - 1, LW_W - 40, 1, 1);
}

/* ------------------------------------------------------------------ */
/* 状态刷新                                                             */
/* ------------------------------------------------------------------ */

static void lw_set_status(const char *text, uint8_t role)
{
    lw_set_text(s_lbl_status, text);
    if (s_lbl_status != NULL) {
        lv_obj_set_style_text_color(s_lbl_status, lw_col(role), 0);
    }
}

static void lw_refresh_status(void)
{
    char buf[160];
    switch (s_conn_state) {
    case LW_CONNECTING:
        snprintf(buf, sizeof(buf), "正在连接 “%s”…", s_conn_ssid);
        lw_set_status(buf, 3);
        break;
    case LW_CONNECTED:
        if (s_web_ok) {
            snprintf(buf, sizeof(buf), "已连接 “%s”\n"
                     "浏览器访问 http://%s\n网页传歌已开启",
                     s_conn_ssid, s_conn_ip);
        } else {
            snprintf(buf, sizeof(buf), "已连接 “%s”\n"
                     "浏览器访问 http://%s\n网页传歌启动失败",
                     s_conn_ssid, s_conn_ip);
        }
        if (s_web_ok) {
            lw_set_status(buf, 2);
        } else {
            lw_set_status(buf, 3);
        }
        break;
    case LW_FAILED:
        snprintf(buf, sizeof(buf), "连接失败：“%s”\n%s",
                 s_conn_ssid, s_conn_reason);
        lw_set_status(buf, 3);
        break;
    case LW_IDLE:
    default:
        lw_set_status("选择一个功能开始使用\n"
                      "首次连接会读取 info/wifi.txt，\n"
                      "连接信息随后加密保存、明文清空", 5);
        break;
    }
}

static void lw_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_built || !s_visible) {
        return;
    }
    lw_refresh_status();
}

/* ------------------------------------------------------------------ */
/* 连接（工作线程内执行，见 harmonia_local_wifi 组件）                   */
/* ------------------------------------------------------------------ */

static void lw_worker_task(void *arg)
{
    const harmonia_lw_net_t *net = (const harmonia_lw_net_t *)arg;

    s_conn_ip[0] = '\0';
    s_conn_reason[0] = '\0';
    const esp_err_t err = harmonia_lw_connect(net, LW_CONNECT_TIMEOUT_MS,
                                              s_conn_ip, sizeof(s_conn_ip),
                                              s_conn_reason,
                                              sizeof(s_conn_reason));
    if (err == ESP_OK) {
        /* 连接成功即自动开启网页传歌：同一套传歌网页跑在 STA 上，
           浏览器直接访问 IP 即可使用，无需再进任何页面。 */
        const esp_err_t serr =
            harmonia_wifi_transfer_start_server_only("/sdcard");
        if (serr != ESP_OK) {
            ESP_LOGW(TAG, "web transfer auto-start failed: %s",
                     esp_err_to_name(serr));
        }
        s_web_ok = (serr == ESP_OK);
        s_conn_state = LW_CONNECTED;
    } else {
        if (s_conn_reason[0] == '\0') {
            snprintf(s_conn_reason, sizeof(s_conn_reason), "连接失败");
        }
        s_conn_state = LW_FAILED;
    }
    s_worker_busy = false;
    vTaskDelete(NULL);
}

static bool lw_spawn_worker(const harmonia_lw_net_t *net)
{
    if (s_worker_busy) {
        return false;
    }
    s_worker_busy = true;
    TaskHandle_t handle = NULL;
    // Wi-Fi 初始化会进入 NVS 并短暂关闭 Flash cache，任务栈必须放内部 RAM。
    BaseType_t ok = xTaskCreatePinnedToCore(lw_worker_task, "wifi_local",
                                            LW_WORK_STACK, (void *)net,
                                            LW_WORK_PRIO, &handle,
                                            tskNO_AFFINITY);
    if (ok != pdPASS) {
        s_worker_busy = false;
        ESP_LOGE(TAG, "create Wi-Fi STA worker failed");
        return false;
    }
    return true;
}

/* 收回 STA：等待工作线程结束 → 先关自动开启的网页服务 → 停射频。 */
static void lw_stop_sta(void)
{
    TickType_t start = xTaskGetTickCount();
    while (s_worker_busy &&
           (xTaskGetTickCount() - start) < pdMS_TO_TICKS(55000)) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (s_worker_busy) {
        ESP_LOGW(TAG, "STA worker did not finish in time; forcing stop");
    }
    /* 网页传歌服务只关自己，不碰 STA（幂等，未开启时为空操作）。 */
    harmonia_wifi_transfer_stop_server_only();
    s_web_ok = false;
    harmonia_lw_stop();
    s_conn_state = LW_IDLE;
}

static void lw_connect(int idx)
{
    if (idx < 0 || idx >= s_net_count || s_worker_busy) {
        return;
    }
    strlcpy(s_conn_ssid, s_nets[idx].ssid, sizeof(s_conn_ssid));
    s_conn_ip[0] = '\0';
    s_conn_reason[0] = '\0';
    s_conn_state = LW_CONNECTING;
    lw_refresh_status();
    if (!lw_spawn_worker(&s_nets[idx])) {
        snprintf(s_conn_reason, sizeof(s_conn_reason), "内存不足，无法启动连接任务");
        s_conn_state = LW_FAILED;
        lw_refresh_status();
    }
}

/* ------------------------------------------------------------------ */
/* 多 Wi-Fi 选择弹窗                                                    */
/* ------------------------------------------------------------------ */

static void lw_pop_close(void)
{
    if (s_pop != NULL) {
        lv_obj_del(s_pop);
        s_pop = NULL;
    }
}

static void lw_pop_bg_cb(lv_event_t *e)
{
    if (lv_event_get_target(e) == s_pop) {
        lw_pop_close();
    }
}

static void lw_pop_row_cb(lv_event_t *e)
{
    const int idx = (int)(intptr_t)lv_event_get_user_data(e);
    lw_pop_close();
    lw_connect(idx);
}

static void lw_show_picker(void)
{
    lw_pop_close();

    /* 不透明遮罩盖住选择页，点空白处关闭。 */
    s_pop = lw_rect(s_root, 0, 0, LW_W, LW_H, 0);
    lv_obj_add_flag(s_pop, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_pop, lw_pop_bg_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *box = lv_obj_create(s_pop);
    lv_obj_remove_style_all(box);
    lv_obj_set_pos(box, 30, 54);
    lv_obj_set_size(box, 400, 352);
    lv_obj_set_style_bg_color(box, lw_col(0), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(box, lw_col(2), 0);
    lv_obj_set_style_border_width(box, 2, 0);
    lv_obj_set_style_border_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_add_flag(box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lw_label(box, 18, 12, 364, "选择要连接的 Wi-Fi",
                               harmonia_font_cjk(), 2, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_transform_zoom(title, 295, 0);
    lv_obj_set_style_transform_pivot_x(title, 0, 0);
    lv_obj_set_style_transform_pivot_y(title, 0, 0);
    lw_rect(box, 0, 43, 400, 1, 2);

    /* SSID 列表：动态内容统一用全字库字体，可滚动。 */
    lv_obj_t *list = lv_obj_create(box);
    lv_obj_remove_style_all(list);
    lv_obj_set_pos(list, 20, 56);
    lv_obj_set_size(list, 360, 232);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_radius(list, 0, 0);
    lv_obj_set_style_pad_all(list, 0, 0);
    lv_obj_add_flag(list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(list, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_AUTO);

    for (int i = 0; i < s_net_count; i++) {
        lv_obj_t *row = lw_hit(list, 0, i * 40, 360, 40);
        lv_obj_add_event_cb(row, lw_pop_row_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);
        lw_label(row, 4, 9, 350, s_nets[i].ssid,
                 harmonia_font_content(), 2, LV_TEXT_ALIGN_LEFT);
        lw_rect(list, 0, (i + 1) * 40 - 1, 360, 1, 1);
    }

    lv_obj_t *cancel = lw_hit(box, 114, 298, 172, 42);
    lv_obj_set_style_border_color(cancel, lw_col(2), 0);
    lv_obj_set_style_border_width(cancel, 2, 0);
    lv_obj_set_style_border_opa(cancel, LV_OPA_COVER, 0);
    lv_obj_add_event_cb(cancel, lw_pop_bg_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *clbl = lw_label(cancel, 0, 8, 172, "取消",
                              harmonia_font_cjk(), 2, LV_TEXT_ALIGN_CENTER);
    lv_obj_set_style_transform_zoom(clbl, 295, 0);
    lv_obj_set_style_transform_pivot_x(clbl, 86, 0);
    lv_obj_set_style_transform_pivot_y(clbl, 0, 0);

    lv_obj_move_foreground(s_pop);
}

/* ------------------------------------------------------------------ */
/* 页面构建与启停                                                       */
/* ------------------------------------------------------------------ */

static void lw_row_local_cb(lv_event_t *e)
{
    (void)e;
    if (s_worker_busy) {
        return;
    }
    const int n = harmonia_lw_load(s_nets, HARMONIA_LW_NET_MAX);
    if (n < 0) {
        lw_set_status("未找到 Wi-Fi 信息\n"
                      "请把 wifi.txt 放入存储卡 info 文件夹\n"
                      "（或根目录），每项两行", 3);
        ui_toast_show("未找到 wifi.txt（info 文件夹或根目录）");
        return;
    }
    s_net_count = n;
    if (n == 0) {
        lw_set_status("wifi.txt 中没有可用的 Wi-Fi\n"
                      "每项两行：第一行名称，第二行密码", 3);
        return;
    }
    if (n == 1) {
        lw_connect(0);
    } else {
        lw_show_picker();
    }
}

static void lw_row_transfer_cb(lv_event_t *e)
{
    (void)e;
    /* 切到热点传歌前先收回 STA 与自动网页服务，避免双模式冲突。 */
    lw_stop_sta();
    lw_pop_close();
    s_conn_state = LW_IDLE;
    s_visible = false;
    lv_timer_pause(s_timer);
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);
    harmonia_wifi_transfer_ui_open();
}

static void lw_build_once(void)
{
    if (s_built) {
        return;
    }

    s_root = lw_rect(lv_screen_active(), 0, 0, LW_W, LW_H, 0);
    /* 全屏可点，拦住底层飞地九宫格的触摸事件。 */
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_root, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *title = lw_label(s_root, 20, 7, 260, "Wi-Fi 传歌",
                               harmonia_font_cjk(), 2, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_transform_zoom(title, 416, 0);
    lv_obj_set_style_transform_pivot_x(title, 0, 0);
    lv_obj_set_style_transform_pivot_y(title, 0, 0);
    lw_label(s_root, 21, 45, 260, "WI-FI TRANSFER",
             &lv_font_montserrat_14, 4, LV_TEXT_ALIGN_LEFT);
    /* 与飞地首页、USB存储、录音机共用同一个返回交互域按钮（含确认弹窗）。 */
    (void)inner_world_ui_return_button_create(s_root);
    lw_rect(s_root, 0, 78, LW_W, 2, 2);

    lw_label(s_root, 20, 88, 420, "连接方式 / CONNECTION MODES",
             harmonia_font_cjk(), 4, LV_TEXT_ALIGN_LEFT);

    (void)lw_row_add(s_root, 112, LV_SYMBOL_WIFI, "连接本地WiFi",
                     "读取 info/wifi.txt，自动连接路由器",
                     lw_row_local_cb, 0);
    (void)lw_row_add(s_root, 182, LV_SYMBOL_UPLOAD, "WiFi热点传歌",
                     "手机扫码连接，通过网页传输歌曲",
                     lw_row_transfer_cb, 1);

    /* 状态区：动态文本（SSID/IP）与中文混排，统一用全字库字体。 */
    s_lbl_status = lw_label(s_root, 20, 270, 420, "",
                            harmonia_font_content(), 5, LV_TEXT_ALIGN_LEFT);
    lv_obj_set_style_transform_zoom(s_lbl_status, 200, 0);
    lv_obj_set_style_transform_pivot_x(s_lbl_status, 0, 0);
    lv_obj_set_style_transform_pivot_y(s_lbl_status, 0, 0);

    s_timer = lv_timer_create(lw_timer_cb, 200, NULL);
    s_built = true;
    lw_refresh_status();
    ESP_LOGI(TAG, "Wi-Fi 传歌选择页已创建（Harmonia 主题）");
}

void harmonia_wifi_local_ui_open(void)
{
    if (s_worker_busy) {
        ESP_LOGW(TAG, "Wi-Fi STA worker is still busy");
        return;
    }

    lw_build_once();
    lw_pop_close();
    s_conn_state = LW_IDLE;
    lw_refresh_status();

    lv_obj_remove_flag(s_root, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_root);
    s_visible = true;
    lv_timer_resume(s_timer);
    if (!s_hold_awake) {
        power_service_set_hold_awake(true);
        s_hold_awake = true;
    }
    ESP_LOGI(TAG, "Wi-Fi 传歌选择页已打开");
}

void harmonia_wifi_local_ui_shutdown(void)
{
    if (!s_built) {
        return;
    }
    lw_pop_close();
    lw_stop_sta();

    s_conn_state = LW_IDLE;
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
    ESP_LOGI(TAG, "Wi-Fi 传歌选择页已关闭");
}
