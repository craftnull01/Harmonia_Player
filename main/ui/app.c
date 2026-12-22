#include "ui/app.h"

#include "ui/main_ui.h"

#include "core/storage/bt_store.h"
#include "core/storage/config_store.h"
#include "core/utils/boot_trace.h"
#include "core/utils/power_service.h"
#include "ui/watchface.h"

#include <stdint.h>

#include "esp_log.h"
#include "lvgl.h"

static const char *TAG = "app";

/* 配置通知/延迟落盘保底仍由 LVGL 任务里的 100ms 定时器统一执行。
 * Harmonia 主界面只读取 config_store 的值，不再创建旧状态栏、通知栏与表盘。 */
#define CONFIG_NOTIFY_POLL_MS 100

static void config_notify_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    config_store_notify_dispatch();
    config_store_flush_pending(false);
    bt_store_flush_pending(false);
}

void app_ui_create(void)
{
    ESP_LOGI(TAG, "Create Harmonia Grid UI");
    lv_timer_create(config_notify_timer_cb, CONFIG_NOTIFY_POLL_MS, NULL);
    main_ui_create();
    watchface_create();
    /* 无操作超时不再直接熄屏，而是先进入 EVA 表盘锁屏；表盘再管理之后的熄屏。 */
    power_service_set_auto_off_cb(watchface_request_lock);
    boot_trace_mark("ui-main");
}

/* 旧封面加载钩子由 main 在主界面首帧提交后调用；Harmonia 主界面不在首屏
 * 解码大封面，因此保留空实现以兼容既有启动流程，不创建旧 now_playing。 */
void app_ui_enable_cover_load(void)
{
}

/* 以下三个页面状态接口供 boot_flow / 电源界面等旧调用方使用。
 * Harmonia 用内部页面枚举管理自己的状态栏，不再有旧 status_bar 对象。 */
void app_status_set_page(uint8_t tab_index)
{
    (void)tab_index;
}

void app_status_set_ui_visible(bool visible)
{
    main_ui_set_visible(visible);
}

void app_status_set_bg_opa(lv_opa_t opa, bool animated)
{
    (void)opa;
    (void)animated;
}
